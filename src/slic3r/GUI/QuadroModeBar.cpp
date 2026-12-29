#include "QuadroModeBar.hpp"

#include "DeviceCore/DevManager.h"
#include "DeviceManager.hpp"
#include "GUI.hpp"
#include "GUI_App.hpp"
#include "PartPlate.hpp"
#include "format.hpp"
#include "I18N.hpp"
#include "Widgets/Button.hpp"
#include "Widgets/Label.hpp"
#include "Widgets/PopupWindow.hpp"
#include "Widgets/ProgressBar.hpp"
#include "Widgets/StaticBox.hpp"
#include "Widgets/TextInput.hpp"
#include "wxExtensions.hpp"
#include "slic3r/Utils/Http.hpp"
#include "libslic3r/AppConfig.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/Utils.hpp"

#include <nlohmann/json.hpp>
#include <boost/algorithm/string.hpp>
#include <boost/filesystem.hpp>
#include <boost/log/trivial.hpp>

#include <algorithm>
#include <chrono>
#include <cctype>
#include <thread>
#include <wx/choicdlg.h>
#include <wx/datetime.h>
#include <wx/event.h>
#include <wx/dcclient.h>
#include <wx/panel.h>
#include <wx/scrolwin.h>
#include <wx/sizer.h>
#include <wx/statbmp.h>
#include <wx/stattext.h>
#include <wx/timer.h>
#include <wx/valtext.h>

#include <cstdlib>
#include <map>
#include <vector>

namespace Slic3r { namespace GUI {
namespace {

static const wxString kQuadroSep = wxString::FromUTF8(" \xC2\xB7 ");

const QuadroProductionMode k_iqex_modes[] = {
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
    case QuadroProductionMode::Copy: return _L_CONTEXT("Copy", "IQEX mode");
    case QuadroProductionMode::Mirror: return _L_CONTEXT("Mirror", "IQEX mode");
    case QuadroProductionMode::Normal: break;
    }
    return _L("Normal");
}

wxString mode_icon(QuadroProductionMode mode)
{
    switch (mode) {
    case QuadroProductionMode::Farm: return "plate_imex_farm_mode";
    case QuadroProductionMode::DualColor: return "plate_imex_dual_color_mode";
    case QuadroProductionMode::Copy: return "plate_imex_copy_mode";
    case QuadroProductionMode::Mirror: return "plate_imex_mirror_mode";
    case QuadroProductionMode::Normal: break;
    }
    return "plate_imex_normal_mode";
}

wxString mode_description(QuadroProductionMode mode)
{
    switch (mode) {
    case QuadroProductionMode::Farm:
        return _L("Copies the same model onto the bed with four heads. Multiple models become one unit.");
    case QuadroProductionMode::DualColor:
        return _L("Two-color Copy or Mirror print with two head pairs.");
    case QuadroProductionMode::Copy:
        return _L("2 copies — T0 prints the left copy, T1 the right copy. T2 and T3 stay parked.");
    case QuadroProductionMode::Mirror:
        return _L("2 copies. T0 prints the model, T1 prints the mirrored copy. T2 and T3 stay parked.");
    case QuadroProductionMode::Normal: break;
    }
    return {};
}

wxString short_date(const std::string& iso)
{
    if (iso.size() >= 10)
        return from_u8(iso.substr(0, 10));
    return from_u8(iso);
}

wxString local_stamp(const std::string& iso)
{
    wxDateTime dt;
    if (!iso.empty() && (dt.ParseISOCombined(from_u8(iso)) || dt.ParseISOCombined(from_u8(iso), ' ')))
        return dt.Format("%d %b %H:%M");
    return short_date(iso);
}

wxString display_ip(const std::string& ip)
{
    std::string host = ip;
    if (host.rfind("http://", 0) == 0)
        host = host.substr(7);
    else if (host.rfind("https://", 0) == 0)
        host = host.substr(8);
    const auto slash = host.find('/');
    if (slash != std::string::npos)
        host.resize(slash);
    const auto colon = host.rfind(':');
    if (colon != std::string::npos && host.find(':') == colon)
        host.resize(colon);
    return from_u8(host);
}

wxColour teal_fill()
{
    return wxGetApp().dark_mode() ? wxColour(36, 58, 56) : wxColour(229, 240, 238);
}

wxColour teal_line()
{
    return wxColour(0, 150, 136);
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

bool http_get(const std::string& url, const std::string& api_key, std::string& body, int timeout_s)
{
    bool ok = false;
    auto http = Http::get(url);
    if (!api_key.empty())
        http.header("X-Api-Key", api_key);
    const QuadroCalibTimeouts timeouts = quadro_calib_get_timeouts();
    http.timeout_connect(timeouts.connect_s).timeout_max(timeout_s)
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

void apply_timeouts_from_config()
{
    QuadroCalibTimeouts timeouts = quadro_calib_get_timeouts();
    if (AppConfig* config = wxGetApp().app_config) {
        auto read = [&](const char* key, int fallback) {
            const std::string text = config->get(key);
            if (text.empty())
                return fallback;
            const int value = std::atoi(text.c_str());
            return value > 0 ? value : fallback;
        };
        timeouts.connect_s     = read("quadro_calib_connect_timeout", timeouts.connect_s);
        timeouts.metadata_s    = read("quadro_calib_metadata_timeout", timeouts.metadata_s);
        timeouts.download_s    = read("quadro_calib_download_timeout", timeouts.download_s);
        timeouts.unreachable_s = read("quadro_calib_unreachable_ttl", timeouts.unreachable_s);
    }
    quadro_calib_set_timeouts(timeouts);
}

void paint_round_dot(wxPanel* dot, const wxColour& colour)
{
    if (dot == nullptr)
        return;
    const wxColour bg = dot->GetParent() ? dot->GetParent()->GetBackgroundColour() : wxGetApp().get_window_default_clr();
    dot->SetBackgroundColour(bg);
    dot->SetForegroundColour(colour);
    if (!dot->GetClientData()) {
        dot->SetClientData(dot);
        dot->Bind(wxEVT_PAINT, [dot](wxPaintEvent&) {
            wxPaintDC dc(dot);
            const wxColour parent_bg = dot->GetParent() ? dot->GetParent()->GetBackgroundColour() : wxGetApp().get_window_default_clr();
            dc.SetBackground(wxBrush(parent_bg));
            dc.Clear();
            dc.SetPen(*wxTRANSPARENT_PEN);
            dc.SetBrush(wxBrush(dot->GetForegroundColour()));
            const wxSize size = dot->GetSize();
            dc.DrawCircle(size.x / 2, size.y / 2, std::max(1, std::min(size.x, size.y) / 2 - 1));
        });
    }
    dot->Refresh();
}

void set_calib_status(QuadroCalibState state, const std::string& dev_id, int percent, const std::string& fetched_at)
{
    QuadroCalibStatus status;
    status.state = state;
    status.dev_id = dev_id;
    status.download_percent = percent;
    status.fetched_at = fetched_at;
    quadro_calib_set_status(status);
}

bool parse_stamp_list(const nlohmann::json& json, std::vector<QuadroCalibFileStamp>& stamps, std::vector<std::string>& names)
{
    const nlohmann::json* files = nullptr;
    if (json.is_object() && json.contains("result")) {
        if (json["result"].is_array())
            files = &json["result"];
        else if (json["result"].is_object() && json["result"].contains("files") && json["result"]["files"].is_array())
            files = &json["result"]["files"];
    }
    if (files == nullptr)
        return false;
    for (const auto& file : *files) {
        if (!file.is_object())
            continue;
        std::string name;
        if (file.contains("path") && file["path"].is_string())
            name = file["path"].get<std::string>();
        else if (file.contains("filename") && file["filename"].is_string())
            name = file["filename"].get<std::string>();
        if (name.empty())
            continue;
        QuadroCalibFileStamp stamp;
        stamp.name = name;
        if (file.contains("modified") && file["modified"].is_number())
            stamp.mtime = file["modified"].get<double>();
        if (file.contains("size") && file["size"].is_number())
            stamp.size = file["size"].get<long long>();
        stamps.push_back(stamp);
        names.push_back(name);
    }
    return !names.empty();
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

class QuadroIqexPopup : public PopupWindow
{
public:
    QuadroIqexPopup(wxWindow* parent, QuadroProductionMode current, const wxString& footer,
                    std::function<void(QuadroProductionMode)> on_pick)
        : PopupWindow(parent, wxBORDER_NONE | wxPU_CONTAINS_CONTROLS)
        , m_on_pick(std::move(on_pick))
    {
        SetBackgroundColour(wxGetApp().get_window_default_clr());
        auto* sizer = new wxBoxSizer(wxVERTICAL);
        auto* title = new wxStaticText(this, wxID_ANY, _L("IQEX mode"));
        title->SetFont(Label::Head_14);
        auto* subtitle = new wxStaticText(this, wxID_ANY, _L("All four modes use the connected printer's calibration"));
        subtitle->SetForegroundColour(wxColour(110, 110, 110));
        sizer->Add(title, 0, wxLEFT | wxRIGHT | wxTOP, FromDIP(12));
        sizer->Add(subtitle, 0, wxLEFT | wxRIGHT | wxTOP, FromDIP(12));
        auto* row = new wxBoxSizer(wxHORIZONTAL);
        int tallest = 0;
        for (QuadroProductionMode mode : k_iqex_modes) {
            wxPanel* card = make_card(mode, mode == current);
            m_cards.push_back(card);
            row->Add(card, 1, wxEXPAND | wxRIGHT, FromDIP(8));
        }
        sizer->Add(row, 0, wxEXPAND | wxALL, FromDIP(12));
        m_footer = new wxStaticText(this, wxID_ANY, footer);
        m_footer->SetForegroundColour(wxColour(110, 110, 110));
        sizer->Add(m_footer, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(12));
        SetSizerAndFit(sizer);
        Layout();
        for (wxPanel* card : m_cards)
            tallest = std::max(tallest, card->GetBestSize().y);
        for (wxPanel* card : m_cards)
            card->SetMinSize(wxSize(card->GetMinSize().x, tallest));
        if (!footer.empty())
            m_footer->Wrap(std::max(FromDIP(200), GetSize().x - FromDIP(24)));
        SetSizerAndFit(sizer);
        Bind(wxEVT_SHOW, [this](wxShowEvent& evt) {
            evt.Skip();
            if (!evt.IsShown())
                Destroy();
        });
    }

private:
    wxPanel* make_card(QuadroProductionMode mode, bool selected)
    {
        auto* card = new wxPanel(this, wxID_ANY);
        card->SetBackgroundColour(selected ? teal_fill() : wxGetApp().get_window_default_clr());
        card->SetMinSize(FromDIP(wxSize(210, -1)));
        auto* row = new wxBoxSizer(wxHORIZONTAL);
        auto* icon = new wxStaticBitmap(card, wxID_ANY, create_scaled_bitmap(into_u8(mode_icon(mode)), card, 36));
        auto* text = new wxBoxSizer(wxVERTICAL);
        wxString heading = mode_label(mode);
        if (selected)
            heading += wxString::FromUTF8("  \xE2\x9C\x93");
        auto* name = new wxStaticText(card, wxID_ANY, heading);
        name->SetFont(Label::Head_14);
        auto* desc = new Label(card, mode_description(mode), LB_AUTO_WRAP);
        desc->SetForegroundColour(wxColour(90, 90, 90));
        desc->Wrap(FromDIP(148));
        desc->SetMinSize(FromDIP(wxSize(148, -1)));
        text->Add(name, 0, wxBOTTOM, FromDIP(4));
        text->Add(desc, 0, wxEXPAND);
        row->Add(icon, 0, wxALL | wxALIGN_TOP, FromDIP(8));
        row->Add(text, 1, wxEXPAND | wxTOP | wxRIGHT | wxBOTTOM, FromDIP(8));
        card->SetSizer(row);
        card->Bind(wxEVT_PAINT, [card, selected](wxPaintEvent&) {
            wxPaintDC dc(card);
            dc.SetPen(wxPen(selected ? teal_line() : wxColour(220, 220, 220), selected ? 2 : 1));
            dc.SetBrush(*wxTRANSPARENT_BRUSH);
            dc.DrawRectangle(0, 0, card->GetSize().x, card->GetSize().y);
        });
        auto pick_card = [this, mode](wxMouseEvent&) { pick(mode); };
        card->Bind(wxEVT_LEFT_DOWN, pick_card);
        icon->Bind(wxEVT_LEFT_DOWN, pick_card);
        name->Bind(wxEVT_LEFT_DOWN, pick_card);
        desc->Bind(wxEVT_LEFT_DOWN, pick_card);
        return card;
    }

    void pick(QuadroProductionMode mode)
    {
        auto handler = m_on_pick;
        Dismiss();
        if (handler)
            handler(mode);
    }

    wxStaticText* m_footer{nullptr};
    std::vector<wxPanel*> m_cards;
    std::function<void(QuadroProductionMode)> m_on_pick;
};

class QuadroPrinterPopup : public PopupWindow
{
public:
    QuadroPrinterPopup(wxWindow* parent, int width, std::function<void(std::string)> on_pick)
        : PopupWindow(parent, wxBORDER_NONE | wxPU_CONTAINS_CONTROLS)
        , m_on_pick(std::move(on_pick))
    {
        const wxColour bg = wxGetApp().dark_mode() ? wxColour(45, 45, 49) : wxColour(255, 255, 255);
        SetBackgroundColour(bg);
        auto* sizer = new wxBoxSizer(wxVERTICAL);
        const std::string selected = quadro_selected_printer_id();
        for (const QuadroSavedPrinter& printer : quadro_saved_printers()) {
            const bool is_selected = printer.dev_id == selected;
            auto* row = new wxPanel(this, wxID_ANY);
            row->SetBackgroundColour(is_selected ? teal_fill() : bg);
            auto* row_sizer = new wxBoxSizer(wxVERTICAL);
            auto* top = new wxBoxSizer(wxHORIZONTAL);
            auto* dot = new wxPanel(row, wxID_ANY, wxDefaultPosition, FromDIP(wxSize(10, 10)));
            paint_round_dot(dot, printer.online ? wxColour(0, 150, 80) : wxColour(160, 160, 160));
            auto* name = new wxStaticText(row, wxID_ANY, from_u8(printer.name));
            name->SetFont(Label::Head_14);
            name->SetBackgroundColour(row->GetBackgroundColour());
            if (!printer.online)
                name->SetForegroundColour(wxColour(140, 140, 140));
            auto* ip = new wxStaticText(row, wxID_ANY, display_ip(printer.ip));
            ip->SetForegroundColour(wxColour(140, 140, 140));
            ip->SetBackgroundColour(row->GetBackgroundColour());
            top->Add(dot, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(6));
            top->Add(name, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(8));
            top->Add(ip, 1, wxALIGN_CENTER_VERTICAL);
            if (is_selected) {
                auto* check = new wxStaticText(row, wxID_ANY, wxString::FromUTF8("\xE2\x9C\x93"));
                check->SetBackgroundColour(row->GetBackgroundColour());
                top->Add(check, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, FromDIP(8));
                check->Bind(wxEVT_LEFT_DOWN, [this, id = printer.dev_id](wxMouseEvent&) { pick(id); });
            }
            row_sizer->Add(top, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(8));
            QuadroCalibRecord record;
            wxString calib = _L("No calibration");
            if (quadro_calib_cache_load(printer.dev_id, record) && !record.fetched_at.empty())
                calib = format_wxstr(_L("Calibration: %1%"), local_stamp(record.fetched_at));
            auto* date = new wxStaticText(row, wxID_ANY, calib);
            date->SetForegroundColour(wxColour(110, 110, 110));
            date->SetBackgroundColour(row->GetBackgroundColour());
            row_sizer->Add(date, 0, wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(8));
            row->SetSizer(row_sizer);
            const std::string id = printer.dev_id;
            auto choose = [this, id](wxMouseEvent&) { pick(id); };
            row->Bind(wxEVT_LEFT_DOWN, choose);
            dot->Bind(wxEVT_LEFT_DOWN, choose);
            name->Bind(wxEVT_LEFT_DOWN, choose);
            ip->Bind(wxEVT_LEFT_DOWN, choose);
            date->Bind(wxEVT_LEFT_DOWN, choose);
            sizer->Add(row, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(4));
        }
        auto* note = new wxStaticText(this, wxID_ANY, _L("To add a new printer: Device tab"));
        note->SetForegroundColour(wxColour(110, 110, 110));
        note->SetBackgroundColour(bg);
        sizer->Add(note, 0, wxEXPAND | wxALL, FromDIP(10));
        SetSizerAndFit(sizer);
        const int popup_width = std::max(width, GetSize().x);
        SetSize(popup_width, GetSize().y + FromDIP(4));
        SetMinSize(wxSize(popup_width, GetSize().y));
        Bind(wxEVT_PAINT, [this, bg](wxPaintEvent&) {
            wxPaintDC dc(this);
            dc.SetBackground(wxBrush(bg));
            dc.Clear();
            dc.SetPen(wxPen(wxColour(180, 180, 180), 1));
            dc.SetBrush(*wxTRANSPARENT_BRUSH);
            dc.DrawRectangle(0, 0, GetSize().x, GetSize().y);
            dc.SetPen(wxPen(wxColour(210, 210, 210), 1));
            dc.DrawLine(2, GetSize().y - 2, GetSize().x - 1, GetSize().y - 2);
            dc.DrawLine(GetSize().x - 2, 2, GetSize().x - 2, GetSize().y - 1);
        });
        Bind(wxEVT_SHOW, [this](wxShowEvent& evt) {
            evt.Skip();
            if (!evt.IsShown())
                Destroy();
        });
    }

private:
    void pick(const std::string& dev_id)
    {
        auto handler = m_on_pick;
        Dismiss();
        if (handler)
            handler(dev_id);
    }

    std::function<void(std::string)> m_on_pick;
};

} // namespace

wxString quadro_mode_title_label(QuadroProductionMode mode)
{
    const char* title = quadro_mode_title(mode);
    return title[0] != '\0' ? _L(title) : wxString();
}

wxString quadro_farm_error_label(const std::string& code, const std::string& fallback, QuadroProductionMode mode)
{
    const bool pair = mode == QuadroProductionMode::Copy || mode == QuadroProductionMode::Mirror;
    const wxString title = quadro_mode_title_label(pair ? mode : QuadroProductionMode::Farm);
    if (code == "SLICE_EMPTY") {
        // TRN %s is the production mode name, such as Copy Mode.
        const wxString text = pair ? _L("%s needs one model on the plate.") : _L("%s needs at least one model on the plate.");
        return format_wxstr(text, title);
    }
    if (code == "SLICE_MULTI_OBJECT")
        return pair ? format_wxstr(_L("%s needs one model on the plate."), title)
                    : _L("Each Farm model must have exactly one copy on the plate.");
    if (code == "SLICE_UNIT_SETTING" || code == "SLICE_UNIT_FIT")
        return from_u8(fallback);
    if (code == "SLICE_UNSUPPORTED_TOOL")
        return format_wxstr(_L("The model uses more than one colour. %s needs a single-colour model."), title);
    if (code == "PLAN_COUNT")
        return pair ? from_u8(fallback) : format_wxstr(_L("%s needs a multiple of 4 copies."), title);
    if (code == "PLAN_DOES_NOT_FIT" || code == "PLAN_BED_BOUNDS")
        return _L("That many copies of this model do not fit on the measured bed.");
    if (code == "PLAN_COPY_GAP" || code == "PLAN_COPY_CLEARANCE")
        return pair ? _L("The copies or the two heads would be too close to each other.")
                    : _L("The copies or the four heads would be too close to each other.");
    if (code == "PLAN_MIRROR_CLEARANCE")
        return _L("The Mirror heads would be too close to each other.");
    if (code == "PLAN_MIRROR_LIMITS")
        return _L("The Mirror heads would leave their carriage limits.");
    if (code == "PLAN_PURGE_LANES")
        return _L("There is not enough room at the front of the bed for the prime lines.");
    if (code == "PROFILE_MESH_MISSING")
        return _L("The selected printer has no saved bed mesh. Run the bed mesh calibration and save it.");
    if (code == "PROFILE_MESH_AMBIGUOUS")
        return format_wxstr(_L("The printer has several saved bed meshes. Choose which one %s should use."), title);
    if (code == "PROFILE_OFFSETS_MISSING" || code == "PROFILE_OFFSETS_INVALID" || code == "PROFILE_OFFSETS_IMPLAUSIBLE" || code == "PROFILE_OFFSETS_REFERENCE")
        return _L("The printer has no usable tool offsets (bed_pin_offsets.json). Run the tool offset calibration.");
    if (code == "PROFILE_PRINTER_CFG" || code == "PROFILE_SECTION_MISSING" || code == "PROFILE_INCLUDE_MISSING" || code == "PROFILE_MACRO_MISSING" || code == "PROFILE_FAN_MISSING")
        return format_wxstr(_L("The printer config is missing a file %s needs (printer.cfg, an include, a carriage or a macro)."), title);
    if (code == "PROFILE_OFFLINE")
        return pair ? format_wxstr(_L("%1% has not downloaded this printer's calibration yet. Connect the printer and select %1% again."), title)
                    : format_wxstr(_L("%s has not downloaded this printer's calibration yet. Connect the printer and select Farm again."), title);
    if (code == "MODE_NOT_READY")
        return _L("This production mode is not available yet.");
    if (code == "PLAN_LAYER_HEIGHT")
        return format_wxstr(_L("This layer height is not suitable for %s."), title);
    if (code == "PLAN_FOUNDATION_RANGE" || code == "PLAN_FOUNDATION")
        return from_u8(fallback);
    return from_u8(fallback);
}

wxString quadro_calib_status_text()
{
    QuadroCalibStatus status = quadro_calib_get_status();
    if (status.state == QuadroCalibState::Missing || status.fetched_at.empty()) {
        const std::string selected = quadro_selected_printer_id();
        QuadroCalibRecord record;
        if (!selected.empty() && quadro_calib_cache_load(selected, record) && !record.fetched_at.empty()) {
            if (status.state == QuadroCalibState::Missing)
                status.state = QuadroCalibState::Current;
            if (status.fetched_at.empty())
                status.fetched_at = record.fetched_at;
        }
    }
    switch (status.state) {
    case QuadroCalibState::Current:
        return _L("Current") + "  " + local_stamp(status.fetched_at);
    case QuadroCalibState::Checking:
        return _L("Checking");
    case QuadroCalibState::Downloading:
        return format_wxstr(_L("Downloading %1%%%"), status.download_percent);
    case QuadroCalibState::Unreachable:
        return status.fetched_at.empty() ? _L("Unreachable") : (_L("Unreachable") + "  " + local_stamp(status.fetched_at));
    case QuadroCalibState::Missing:
        break;
    }
    return _L("No calibration");
}

QuadroModeBar::QuadroModeBar(wxWindow* parent)
    : wxPanel(parent, wxID_ANY)
{
    SetBackgroundColour(wxGetApp().get_window_default_clr());
    auto* sizer = new wxBoxSizer(wxHORIZONTAL);
    auto* segment = new wxBoxSizer(wxHORIZONTAL);
    m_normal = new Button(this, _L("Normal"));
    m_normal->SetStyle(ButtonStyle::Confirm, ButtonType::Compact);
    m_normal->SetMinSize(FromDIP(wxSize(132, 28)));
    m_normal->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { select(QuadroProductionMode::Normal, true); });
    m_iqex = new Button(this, wxString("IQEX") + wxString::FromUTF8(" \xE2\x96\xBE"));
    m_iqex->SetStyle(ButtonStyle::Regular, ButtonType::Compact);
    m_iqex->SetMinSize(FromDIP(wxSize(132, 28)));
    m_iqex->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { open_iqex_popup(); });
    segment->Add(m_normal, 1, wxEXPAND);
    segment->Add(m_iqex, 1, wxEXPAND);
    m_summary = new wxStaticText(this, wxID_ANY, wxEmptyString);
    m_dot = new wxPanel(this, wxID_ANY, wxDefaultPosition, FromDIP(wxSize(10, 10)));
    m_dot->SetBackgroundColour(wxColour(160, 160, 160));
    m_printer = new wxStaticText(this, wxID_ANY, wxEmptyString);
    sizer->Add(segment, 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(4));
    sizer->AddStretchSpacer();
    sizer->Add(m_summary, 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(4));
    sizer->Add(m_dot, 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(4));
    sizer->Add(m_printer, 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(4));
    SetSizer(sizer);
    select(QuadroProductionMode::Normal, false);
}

void QuadroModeBar::select(QuadroProductionMode mode, bool notify)
{
    m_mode = mode;
    refresh_labels();
    Layout();
    if (GetParent())
        GetParent()->Layout();
    if (notify && m_on_mode)
        m_on_mode(mode);
}

void QuadroModeBar::refresh_labels()
{
    const bool iqex = m_mode != QuadroProductionMode::Normal;
    m_normal->SetStyle(iqex ? ButtonStyle::Regular : ButtonStyle::Confirm, ButtonType::Compact);
    m_iqex->SetStyle(iqex ? ButtonStyle::Confirm : ButtonStyle::Regular, ButtonType::Compact);
    m_iqex->SetLabel(iqex ? (wxString("IQEX: ") + mode_label(m_mode) + wxString::FromUTF8(" \xE2\x96\xBE"))
                          : (wxString("IQEX") + wxString::FromUTF8(" \xE2\x96\xBE")));
}

void QuadroModeBar::open_iqex_popup()
{
    if (m_popup && m_popup->IsShown())
        return;
    wxString footer;
    const std::string selected = quadro_selected_printer_id();
    for (const QuadroSavedPrinter& printer : quadro_saved_printers()) {
        if (printer.dev_id == selected) {
            footer = from_u8(printer.name);
            break;
        }
    }
    QuadroCalibStatus status = quadro_calib_get_status();
    if (status.state == QuadroCalibState::Missing || status.fetched_at.empty()) {
        QuadroCalibRecord record;
        if (!selected.empty() && quadro_calib_cache_load(selected, record) && !record.fetched_at.empty()) {
            if (status.state == QuadroCalibState::Missing)
                status.state = QuadroCalibState::Current;
            if (status.fetched_at.empty())
                status.fetched_at = record.fetched_at;
        }
    }
    wxString calib;
    switch (status.state) {
    case QuadroCalibState::Current:
        calib = _L("Current") + kQuadroSep + local_stamp(status.fetched_at);
        break;
    case QuadroCalibState::Checking:
        calib = _L("Checking");
        break;
    case QuadroCalibState::Downloading:
        calib = format_wxstr(_L("Downloading %1%%%"), status.download_percent);
        break;
    case QuadroCalibState::Unreachable:
        calib = status.fetched_at.empty() ? _L("Unreachable") : (_L("Unreachable") + kQuadroSep + local_stamp(status.fetched_at));
        break;
    case QuadroCalibState::Missing:
        calib = _L("No calibration");
        break;
    }
    if (!calib.empty()) {
        if (!footer.empty())
            footer += kQuadroSep;
        footer += calib;
    }
    auto* popup = new QuadroIqexPopup(m_iqex, m_mode, footer, [this](QuadroProductionMode mode) {
        m_popup = nullptr;
        select(mode, true);
    });
    m_popup = popup;
    popup->Bind(wxEVT_SHOW, [this](wxShowEvent& evt) {
        evt.Skip();
        if (!evt.IsShown())
            m_popup = nullptr;
    });
    popup->Position(m_iqex->ClientToScreen(wxPoint(0, 0)), wxSize(0, m_iqex->GetSize().y));
    popup->Popup();
}

void QuadroModeBar::sync(QuadroProductionMode mode, const wxString& summary, const wxString& printer,
                         bool printer_online, const wxString& calib, bool enabled)
{
    m_internal = true;
    if (mode != m_mode)
        select(mode, false);
    const bool iqex = mode != QuadroProductionMode::Normal;
    m_summary->SetLabel(iqex ? summary : wxString());
    m_printer->SetLabel(iqex ? printer : wxString());
    m_calib = calib;
    m_dot->Show(iqex);
    m_dot->SetBackgroundColour(printer_online ? wxColour(0, 150, 80) : wxColour(160, 160, 160));
    m_dot->Refresh();
    m_normal->Enable(enabled);
    m_iqex->Enable(enabled);
    m_internal = false;
    Layout();
    if (GetParent())
        GetParent()->Layout();
}

QuadroPrinterBox::QuadroPrinterBox(wxWindow* parent)
    : wxPanel(parent, wxID_ANY)
{
    SetBackgroundColour(wxGetApp().get_window_default_clr());
    auto* sizer = new wxBoxSizer(wxVERTICAL);
    auto* title = new wxStaticText(this, wxID_ANY, _L("Connected printer"));
    title->SetForegroundColour(wxColour(120, 120, 120));
    m_picker = new StaticBox(this);
    m_picker->SetCornerRadius(FromDIP(6));
    m_picker->SetBorderColor(wxColour(219, 219, 219));
    m_picker->SetMinSize(FromDIP(wxSize(-1, 32)));
    auto* picker_row = new wxBoxSizer(wxHORIZONTAL);
    m_picker_dot = new wxPanel(m_picker, wxID_ANY, wxDefaultPosition, FromDIP(wxSize(10, 10)));
    paint_round_dot(m_picker_dot, wxColour(160, 160, 160));
    m_picker_name = new wxStaticText(m_picker, wxID_ANY, _L("Select a printer"));
    m_picker_ip = new wxStaticText(m_picker, wxID_ANY, wxEmptyString);
    m_picker_ip->SetForegroundColour(wxColour(140, 140, 140));
    m_picker_arrow = new wxStaticText(m_picker, wxID_ANY, wxString::FromUTF8("\xE2\x96\xBE"));
    picker_row->Add(m_picker_dot, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, FromDIP(8));
    picker_row->Add(m_picker_name, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, FromDIP(6));
    picker_row->Add(m_picker_ip, 1, wxALIGN_CENTER_VERTICAL | wxLEFT, FromDIP(8));
    picker_row->Add(m_picker_arrow, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(8));
    m_picker->SetSizer(picker_row);
    auto open_picker = [this](wxMouseEvent&) { open_printer_popup(); };
    m_picker->Bind(wxEVT_LEFT_DOWN, open_picker);
    m_picker_dot->Bind(wxEVT_LEFT_DOWN, open_picker);
    m_picker_name->Bind(wxEVT_LEFT_DOWN, open_picker);
    m_picker_ip->Bind(wxEVT_LEFT_DOWN, open_picker);
    m_picker_arrow->Bind(wxEVT_LEFT_DOWN, open_picker);
    auto* calib_row = new wxBoxSizer(wxHORIZONTAL);
    m_calib_icon = new wxStaticBitmap(this, wxID_ANY, create_scaled_bitmap("quadro_calib_missing", this, 16));
    m_calib = new wxStaticText(this, wxID_ANY, wxEmptyString);
    m_refresh = new ScalableButton(this, wxID_ANY, "refresh");
    m_refresh->SetToolTip(_L("Refresh calibration"));
    m_action = new Button(this, wxEmptyString);
    m_action->SetStyle(ButtonStyle::Regular, ButtonType::Compact);
    calib_row->Add(m_calib_icon, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(8));
    calib_row->Add(m_calib, 1, wxALIGN_CENTER_VERTICAL);
    calib_row->Add(m_refresh, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, FromDIP(8));
    calib_row->Add(m_action, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, FromDIP(8));
    m_progress = new ProgressBar(this, wxID_ANY, 100, wxDefaultPosition, FromDIP(wxSize(-1, 14)), false);
    m_progress->ShowNumber(true);
    sizer->Add(title, 0, wxLEFT | wxRIGHT | wxTOP, FromDIP(4));
    sizer->Add(m_picker, 0, wxEXPAND | wxTOP | wxBOTTOM, FromDIP(4));
    sizer->Add(calib_row, 0, wxEXPAND | wxBOTTOM, FromDIP(4));
    sizer->Add(m_progress, 0, wxEXPAND | wxBOTTOM, FromDIP(4));
    SetSizer(sizer);
    auto refresh_now = [this](wxCommandEvent&) {
        if (m_on_refresh)
            m_on_refresh(true);
    };
    m_refresh->Bind(wxEVT_BUTTON, refresh_now);
    m_action->Bind(wxEVT_BUTTON, refresh_now);
    m_timer = new wxTimer(this);
    Bind(wxEVT_TIMER, [this](wxTimerEvent&) { refresh(); });
    m_timer->Start(400);
    Hide();
}

void QuadroPrinterBox::open_printer_popup()
{
    if (m_popup && m_popup->IsShown())
        return;
    auto* popup = new QuadroPrinterPopup(m_picker, m_picker->GetSize().x, [this](std::string dev_id) {
        m_popup = nullptr;
        if (quadro_select_printer(dev_id) && m_on_printer) {
            m_seen_dev_id = dev_id;
            m_on_printer();
        }
        refresh();
    });
    m_popup = popup;
    popup->Bind(wxEVT_SHOW, [this](wxShowEvent& evt) {
        evt.Skip();
        if (!evt.IsShown())
            m_popup = nullptr;
    });
    popup->Position(m_picker->ClientToScreen(wxPoint(0, 0)), wxSize(0, m_picker->GetSize().y));
    popup->Popup();
}

QuadroPrinterBox::~QuadroPrinterBox()
{
    if (m_timer) {
        m_timer->Stop();
        delete m_timer;
        m_timer = nullptr;
    }
}

void QuadroPrinterBox::refresh()
{
    if (!IsShown())
        return;
    const auto printers = quadro_saved_printers();
    const std::string selected = quadro_selected_printer_id();
    if (selected != m_seen_dev_id) {
        const bool switched = !m_seen_dev_id.empty() && !selected.empty();
        m_seen_dev_id = selected;
        if (switched && m_on_printer)
            m_on_printer();
    }
    wxString picker_name = _L("Select a printer");
    wxString picker_ip;
    bool picker_online = false;
    for (const QuadroSavedPrinter& printer : printers) {
        if (printer.dev_id != selected)
            continue;
        picker_name = from_u8(printer.name);
        picker_ip = display_ip(printer.ip);
        picker_online = printer.online;
        if (!printer.online)
            picker_name += "  " + _L("Offline");
        break;
    }
    m_picker_name->SetLabel(picker_name);
    m_picker_ip->SetLabel(picker_ip);
    paint_round_dot(m_picker_dot, picker_online ? wxColour(0, 150, 80) : wxColour(160, 160, 160));
    m_picker_name->SetForegroundColour(picker_online || selected.empty() ? wxColour(38, 46, 48) : wxColour(140, 140, 140));

    QuadroCalibStatus status = quadro_calib_get_status();
    if (status.state == QuadroCalibState::Missing || status.fetched_at.empty()) {
        QuadroCalibRecord record;
        if (!selected.empty() && quadro_calib_cache_load(selected, record) && !record.fetched_at.empty()) {
            if (status.state == QuadroCalibState::Missing)
                status.state = QuadroCalibState::Current;
            if (status.fetched_at.empty())
                status.fetched_at = record.fetched_at;
        }
    }
    m_progress->Hide();
    m_action->Hide();
    m_refresh->Hide();
    m_calib->SetForegroundColour(wxColour(38, 46, 48));
    const bool estimated = quadro_farm_get_job().profile.fingerprint == k_quadro_estimated_fingerprint;
    switch (status.state) {
    case QuadroCalibState::Current:
        if (estimated) {
            m_calib_icon->SetBitmap(create_scaled_bitmap("quadro_calib_missing", this, 16));
            m_calib->SetLabel(_L("Estimated: no calibration"));
        } else {
            m_calib_icon->SetBitmap(create_scaled_bitmap("quadro_calib_current", this, 16));
            m_calib->SetLabel(_L("Current") + kQuadroSep + local_stamp(status.fetched_at));
            m_refresh->Show();
        }
        break;
    case QuadroCalibState::Downloading:
        m_calib_icon->SetBitmap(create_scaled_bitmap("quadro_calib_download", this, 16));
        m_calib->SetLabel(format_wxstr(_L("Downloading %1%%%"), status.download_percent));
        m_progress->SetValue(status.download_percent);
        m_progress->Show();
        break;
    case QuadroCalibState::Unreachable:
        m_calib_icon->SetBitmap(create_scaled_bitmap("quadro_calib_unreachable", this, 16));
        m_calib->SetLabel(status.fetched_at.empty() ? _L("Unreachable") : (_L("Unreachable") + kQuadroSep + local_stamp(status.fetched_at)));
        m_action->SetLabel(_L("Try again"));
        m_action->SetToolTip(_L("Try downloading the calibration again"));
        m_action->Show();
        break;
    case QuadroCalibState::Missing:
        m_calib_icon->SetBitmap(create_scaled_bitmap("quadro_calib_missing", this, 16));
        m_calib->SetLabel(estimated ? _L("Estimated: no calibration") : _L("No calibration"));
        m_action->SetLabel(_L("Download"));
        m_action->SetToolTip(_L("Download the calibration from the selected printer"));
        m_action->Show();
        break;
    case QuadroCalibState::Checking:
        m_calib_icon->SetBitmap(create_scaled_bitmap("quadro_calib_download", this, 16));
        m_calib->SetLabel(_L("Checking"));
        break;
    }
    Layout();
    if (GetParent())
        GetParent()->Layout();
}

QuadroFarmBox::QuadroFarmBox(wxWindow* parent)
    : wxPanel(parent, wxID_ANY)
{
    SetBackgroundColour(wxGetApp().get_window_default_clr());
    auto* sizer = new wxBoxSizer(wxVERTICAL);
    m_title = new StaticBox(this, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxTAB_TRAVERSAL | wxBORDER_NONE);
    m_title->SetBackgroundColor(StateColor(std::pair<wxColour, int>(wxColour(248, 248, 248), StateColor::Normal)));
    m_title->SetBackgroundColor2(0xF1F1F1);
    auto* title_row = new wxBoxSizer(wxHORIZONTAL);
    m_title_icon = new ScalableButton(m_title, wxID_ANY, "plate_imex_farm_mode");
    m_title_label = new Label(m_title, _L("Farm"), LB_PROPAGATE_MOUSE_EVENT);
    title_row->Add(m_title_icon, 0, wxALIGN_CENTER | wxLEFT, FromDIP(8));
    title_row->Add(m_title_label, 0, wxALIGN_CENTER | wxLEFT, FromDIP(6));
    title_row->SetMinSize(-1, FromDIP(30));
    m_title->SetSizer(title_row);
    auto toggle = [this](wxMouseEvent&) { set_expanded(!m_expanded, true); };
    m_title->Bind(wxEVT_LEFT_DOWN, toggle);
    m_title_icon->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { set_expanded(!m_expanded, true); });

    m_content = new wxPanel(this, wxID_ANY);
    m_content->SetBackgroundColour(wxGetApp().get_window_default_clr());
    auto* content = new wxBoxSizer(wxVERTICAL);
    m_estimated = new wxStaticText(m_content, wxID_ANY, _L("Estimated: no calibration"));
    m_estimated->SetForegroundColour(wxColour(180, 90, 0));
    auto* copies = new wxBoxSizer(wxHORIZONTAL);
    m_copies = copies;
    auto* copies_label = new wxStaticText(m_content, wxID_ANY, _L("Copies"));
    const wxSize control_size = FromDIP(wxSize(28, 24));
    m_minus = new Button(m_content, "-");
    m_minus->SetStyle(ButtonStyle::Regular, ButtonType::Compact);
    m_minus->SetMinSize(control_size);
    m_minus->SetMaxSize(control_size);
    m_count = new TextInput(m_content, "4", wxEmptyString, wxEmptyString, wxDefaultPosition, FromDIP(wxSize(48, 24)), wxTE_CENTRE);
    m_count->SetMinSize(FromDIP(wxSize(48, 24)));
    m_count->SetMaxSize(FromDIP(wxSize(48, 24)));
    m_count->GetTextCtrl()->SetValidator(wxTextValidator(wxFILTER_DIGITS));
    m_count->GetTextCtrl()->SetMaxLength(3);
    m_plus = new Button(m_content, "+");
    m_plus->SetStyle(ButtonStyle::Regular, ButtonType::Compact);
    m_plus->SetMinSize(control_size);
    m_plus->SetMaxSize(control_size);
    m_maximum = new Button(m_content, _L("Max"));
    m_maximum->SetStyle(ButtonStyle::Regular, ButtonType::Compact);
    m_maximum->SetMinSize(FromDIP(wxSize(44, 24)));
    m_maximum->SetMaxSize(FromDIP(wxSize(44, 24)));
    copies->Add(copies_label, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(8));
    copies->Add(m_minus, 0, wxALIGN_CENTER_VERTICAL);
    copies->Add(m_count, 0, wxALIGN_CENTER_VERTICAL | wxLEFT | wxRIGHT, FromDIP(4));
    copies->Add(m_plus, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(8));
    copies->Add(m_maximum, 0, wxALIGN_CENTER_VERTICAL);
    m_note = new wxStaticText(m_content, wxID_ANY, wxEmptyString);
    m_note->SetForegroundColour(wxColour(120, 120, 120));
    m_unit = new wxStaticText(m_content, wxID_ANY, wxEmptyString);
    m_plate = new wxStaticText(m_content, wxID_ANY, wxEmptyString);
    m_foundation = new wxStaticText(m_content, wxID_ANY, wxEmptyString);
    const int inset = FromDIP(12);
    content->Add(m_estimated, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, inset);
    content->Add(m_note, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, inset);
    content->Add(copies, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, inset);
    content->Add(m_unit, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, inset);
    content->Add(m_plate, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, inset);
    content->Add(m_foundation, 0, wxEXPAND | wxALL, inset);
    m_content->SetSizer(content);

    sizer->Add(m_title, 0, wxEXPAND);
    sizer->Add(m_content, 0, wxEXPAND);
    SetSizer(sizer);
    m_minus->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { apply_count(m_count_value - 4); });
    m_plus->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { apply_count(m_count_value + 4); });
    m_count->Bind(wxEVT_TEXT_ENTER, [this](wxCommandEvent&) { commit_count_text(); });
    m_count->Bind(wxEVT_KILL_FOCUS, [this](wxFocusEvent& evt) {
        commit_count_text();
        evt.Skip();
    });
    m_maximum->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        if (m_fit_count >= 4)
            apply_count(m_fit_count);
    });
    bool expanded = true;
    if (AppConfig* config = wxGetApp().app_config) {
        const std::string stored = config->get("quadro_farm_section_expanded");
        if (!stored.empty())
            expanded = AppConfig::is_true(stored);
    }
    set_expanded(expanded, false);
    Hide();
}

void QuadroFarmBox::set_expanded(bool expanded, bool persist)
{
    m_expanded = expanded;
    if (m_content)
        m_content->Show(expanded);
    if (persist) {
        if (AppConfig* config = wxGetApp().app_config)
            config->set_bool("quadro_farm_section_expanded", expanded);
    }
    Layout();
    if (GetParent()) {
        GetParent()->Layout();
        if (auto* scrolled = dynamic_cast<wxScrolledWindow*>(GetParent()))
            scrolled->FitInside();
    }
}

void QuadroFarmBox::apply_count(int count)
{
    if (m_mode != QuadroProductionMode::Farm)
        return;
    count = std::max(4, std::min(k_quadro_farm_count_cap, (count / 4) * 4));
    if (m_fit_count >= 4)
        count = std::min(count, m_fit_count);
    m_count_value = count;
    m_count->GetTextCtrl()->ChangeValue(wxString::Format("%d", count));
    refresh_count_buttons();
    if (m_on_count)
        m_on_count(count);
}

void QuadroFarmBox::commit_count_text()
{
    if (m_internal || m_count == nullptr || m_mode != QuadroProductionMode::Farm)
        return;
    const wxString text = m_count->GetTextCtrl()->GetValue();
    long parsed = 0;
    if (text.empty() || !text.ToLong(&parsed) || parsed < 0) {
        m_count->GetTextCtrl()->ChangeValue(wxString::Format("%d", m_count_value));
        return;
    }
    // Nearest multiple of 4; a midpoint rounds up (6 -> 8, 10 -> 12).
    int count = int((parsed + 2) / 4 * 4);
    int limit = k_quadro_farm_count_cap;
    if (m_fit_count >= 4)
        limit = std::min(limit, (m_fit_count / 4) * 4);
    if (count > limit)
        count = std::max(4, limit);
    apply_count(count);
}

void QuadroFarmBox::refresh_count_buttons()
{
    const bool active = !m_empty_plate;
    m_minus->Enable(active && m_count_value > 4);
    const bool at_max = m_fit_count >= 4 && m_count_value >= m_fit_count;
    m_plus->Enable(active && (m_fit_count < 4 || !at_max));
    m_maximum->Enable(active && m_fit_count >= 4 && !at_max);
    m_count->Enable(true);
}

void QuadroFarmBox::sync(int count, int fit_count, const wxString& unit, const wxString& plate, const wxString& foundation,
                         bool foundation_warn, bool estimated, const wxString& note, bool empty_plate, QuadroProductionMode mode)
{
    m_internal = true;
    if (mode != m_mode) {
        m_mode = mode;
        m_title_icon->SetBitmap_(into_u8(mode_icon(mode)));
        m_title_label->SetLabel(mode_label(mode));
        m_title->Layout();
        m_content->GetSizer()->Show(m_copies, mode == QuadroProductionMode::Farm);
    }
    m_empty_plate = empty_plate;
    m_fit_count = fit_count;
    if (count >= 4)
        m_count_value = count;
    m_count->GetTextCtrl()->ChangeValue(wxString::Format("%d", m_count_value));
    refresh_count_buttons();
    m_estimated->Show(!empty_plate && estimated);
    m_note->SetLabel(note);
    m_note->Show(!note.empty());
    m_unit->SetLabel(unit);
    m_unit->Show(!empty_plate && !unit.empty());
    m_plate->SetLabel(plate);
    m_plate->Show(!empty_plate && !plate.empty());
    m_foundation->SetLabel(foundation_warn ? (foundation + wxString::FromUTF8("  \xE2\x9A\xA0")) : foundation);
    m_foundation->SetForegroundColour(foundation_warn ? wxColour(180, 90, 0) : wxColour(0, 0, 0));
    m_foundation->Show(!empty_plate && !foundation.empty());
    m_internal = false;
    Layout();
    if (GetParent())
        GetParent()->Layout();
}

std::vector<QuadroSavedPrinter> quadro_saved_printers()
{
    std::vector<QuadroSavedPrinter> printers;
    Slic3r::DeviceManager* devices = wxGetApp().getDeviceManager();
    if (devices == nullptr)
        return printers;
    const auto machines = devices->get_my_machine_list(devices->get_current_printer_agent_id());
    for (const auto& entry : machines) {
        if (entry.second == nullptr || entry.second->get_dev_id().empty())
            continue;
        QuadroSavedPrinter printer;
        printer.dev_id = entry.second->get_dev_id();
        printer.name = entry.second->get_dev_name();
        if (printer.name.empty())
            printer.name = printer.dev_id;
        printer.ip = entry.second->get_dev_ip();
        printer.online = entry.second->is_online();
        printers.push_back(std::move(printer));
    }
    return printers;
}

std::string quadro_selected_printer_id()
{
    Slic3r::DeviceManager* devices = wxGetApp().getDeviceManager();
    Slic3r::MachineObject* machine = devices ? devices->get_selected_machine() : nullptr;
    return machine ? machine->get_dev_id() : std::string();
}

bool quadro_select_printer(const std::string& dev_id)
{
    if (dev_id.empty())
        return false;
    bool listed = false;
    for (const QuadroSavedPrinter& printer : quadro_saved_printers()) {
        if (printer.dev_id == dev_id) {
            listed = true;
            break;
        }
    }
    if (!listed)
        return false;
    Slic3r::DeviceManager* devices = wxGetApp().getDeviceManager();
    return devices != nullptr && devices->set_selected_machine(dev_id);
}

QuadroFarmFetchTarget quadro_farm_fetch_target()
{
    apply_timeouts_from_config();
    QuadroFarmFetchTarget target;
    Slic3r::DeviceManager* devices = wxGetApp().getDeviceManager();
    Slic3r::MachineObject* machine = devices ? devices->get_selected_machine() : nullptr;
    if (machine == nullptr)
        return target;
    target.machine_id = machine->get_dev_id();
    target.base_url = machine_base_url(machine);
    target.api_key = machine->get_access_code();
    return target;
}

QuadroFarmFetchResult quadro_farm_fetch_files(const QuadroFarmFetchTarget& target, bool force)
{
    struct Timing {
        std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
        bool main_thread = wxIsMainThread();
        ~Timing()
        {
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
            BOOST_LOG_TRIVIAL(info) << "[FarmTiming] quadro_pull_machine_profile ms=" << ms
                                    << " main_thread=" << (main_thread ? 1 : 0);
        }
    } timing;
    QuadroFarmFetchResult result;
    QuadroCalibRecord cached_record;
    if (!target.machine_id.empty()) {
        result.have_cache = quadro_farm_cache_load(target.machine_id, result.cached);
        quadro_calib_cache_load(target.machine_id, cached_record);
        if (!result.have_cache && !cached_record.files.empty()) {
            result.cached = quadro_parse_config_files(cached_record.files, cached_record.mesh_name);
            result.cached.machine_id = target.machine_id;
            result.cached.fetched_at = cached_record.fetched_at;
            result.cached.from_cache = true;
            result.have_cache = result.cached.ok;
        }
    }
    if (force)
        quadro_calib_clear_unreachable(target.machine_id);
    else if (quadro_calib_unreachable_remembered(target.machine_id)) {
        result.unreachable = true;
        set_calib_status(result.have_cache ? QuadroCalibState::Unreachable : QuadroCalibState::Missing,
                         target.machine_id, 0, result.have_cache ? result.cached.fetched_at : std::string());
        return result;
    }
    set_calib_status(QuadroCalibState::Checking, target.machine_id, 0, result.have_cache ? result.cached.fetched_at : std::string());
    if (target.base_url.empty()) {
        result.unreachable = true;
        quadro_calib_remember_unreachable(target.machine_id);
        set_calib_status(result.have_cache ? QuadroCalibState::Unreachable : QuadroCalibState::Missing,
                         target.machine_id, 0, result.have_cache ? result.cached.fetched_at : std::string());
        return result;
    }

    const QuadroCalibTimeouts timeouts = quadro_calib_get_timeouts();
    std::string body;
    std::vector<std::string> names;
    bool listed = false;
    if (http_get(target.base_url + "/server/files/list?root=config", target.api_key, body, timeouts.metadata_s))
        listed = parse_stamp_list(nlohmann::json::parse(body, nullptr, false), result.stamps, names);
    if (!listed) {
        body.clear();
        result.stamps.clear();
        names.clear();
        if (http_get(target.base_url + "/server/files/directory?path=config", target.api_key, body, timeouts.metadata_s))
            listed = parse_stamp_list(nlohmann::json::parse(body, nullptr, false), result.stamps, names);
    }
    if (!listed) {
        result.unreachable = true;
        quadro_calib_remember_unreachable(target.machine_id);
        set_calib_status(result.have_cache ? QuadroCalibState::Unreachable : QuadroCalibState::Missing,
                         target.machine_id, 0, result.have_cache ? result.cached.fetched_at : std::string());
        return result;
    }
    quadro_calib_clear_unreachable(target.machine_id);

    std::vector<std::string> tracked = cached_record.files.empty()
        ? std::vector<std::string>{"printer.cfg", "bed_pin_offsets.json"}
        : quadro_calib_tracked_names(cached_record.files);
    result.stamps = quadro_calib_filter_stamps(result.stamps, tracked);
    const bool stamps_complete = !result.stamps.empty() && std::all_of(result.stamps.begin(), result.stamps.end(), [](const QuadroCalibFileStamp& stamp) {
        return stamp.size > 0 || stamp.mtime > 0;
    });
    if (!force && stamps_complete && result.have_cache && !quadro_calib_needs_download(cached_record, result.stamps, false)) {
        result.files = cached_record.files.empty() ? result.cached.source_files : cached_record.files;
        result.fresh = true;
        result.downloaded = result.files.count("printer.cfg") != 0 || result.have_cache;
        set_calib_status(QuadroCalibState::Current, target.machine_id, 100, result.cached.fetched_at);
        return result;
    }

    set_calib_status(QuadroCalibState::Downloading, target.machine_id, 0, result.have_cache ? result.cached.fetched_at : std::string());
    auto download = [&](const std::string& name) {
        if (result.files.count(name))
            return;
        std::string text;
        if (http_get(target.base_url + "/server/files/config/" + url_encode(name), target.api_key, text, timeouts.download_s))
            result.files[name] = std::move(text);
        const int total = std::max(1, (int)tracked.size());
        const int percent = std::min(99, (int)result.files.size() * 100 / total);
        set_calib_status(QuadroCalibState::Downloading, target.machine_id, percent,
                         result.have_cache ? result.cached.fetched_at : std::string());
    };
    std::vector<std::string> pending{"printer.cfg"};
    while (!pending.empty()) {
        const std::string name = pending.back();
        pending.pop_back();
        download(name);
        const auto found = result.files.find(name);
        if (found == result.files.end())
            continue;
        for (const std::string& include : quadro_calib_includes_in(found->second)) {
            if (!result.files.count(include))
                pending.push_back(include);
        }
    }
    download("bed_pin_offsets.json");
    tracked = quadro_calib_tracked_names(result.files);
    for (auto it = result.files.begin(); it != result.files.end();) {
        if (std::find(tracked.begin(), tracked.end(), it->first) == tracked.end())
            it = result.files.erase(it);
        else
            ++it;
    }
    result.stamps = quadro_calib_filter_stamps(result.stamps, tracked);
    result.downloaded = result.files.count("printer.cfg") != 0;
    if (!result.downloaded) {
        result.unreachable = true;
        quadro_calib_remember_unreachable(target.machine_id);
        set_calib_status(result.have_cache ? QuadroCalibState::Unreachable : QuadroCalibState::Missing,
                         target.machine_id, 0, result.have_cache ? result.cached.fetched_at : std::string());
    }
    return result;
}

bool quadro_farm_apply_fetch(wxWindow* parent, const QuadroFarmFetchTarget& target, const QuadroFarmFetchResult& fetched,
                             QuadroMachineProfile& out, wxString& status, QuadroProductionMode mode)
{
    auto use_cache = [&](const wxString& reason) {
        if (fetched.have_cache) {
            out = fetched.cached;
            status = _L("Unreachable") + " " + reason + " " + from_u8(out.fetched_at);
            set_calib_status(QuadroCalibState::Unreachable, target.machine_id, 0, out.fetched_at);
            return true;
        }
        status = quadro_farm_error_label("PROFILE_OFFLINE", {}, mode);
        out = {};
        out.errors.push_back({"PROFILE_OFFLINE", into_u8(status)});
        set_calib_status(QuadroCalibState::Missing, target.machine_id, 0, {});
        return false;
    };
    if (target.base_url.empty())
        return use_cache(_L("Using the last printer calibration from"));
    if (fetched.fresh && fetched.have_cache) {
        out = fetched.cached;
        out.from_cache = true;
        status = _L("Printer calibration is current") + " " + from_u8(out.fetched_at);
        set_calib_status(QuadroCalibState::Current, target.machine_id, 100, out.fetched_at);
        return out.ok;
    }
    if (!fetched.downloaded)
        return use_cache(_L("The printer did not answer. Using the last calibration from"));

    QuadroMachineProfile profile = quadro_parse_config_files(fetched.files, fetched.cached.mesh_name);
    if (!profile.ok && profile.mesh_names.size() > 1) {
        wxArrayString choices;
        for (const std::string& name : profile.mesh_names)
            choices.Add(from_u8(name));
        // TRN %s is the production mode name, such as Copy Mode.
        const wxString prompt = format_wxstr(_L("This printer has more than one saved bed mesh. Choose the mesh %s should use."),
                                             quadro_mode_title_label(mode));
        const int index = wxGetSingleChoiceIndex(prompt, _L("Bed mesh"), choices, parent);
        if (index < 0) {
            status = quadro_farm_error_label("PROFILE_MESH_AMBIGUOUS", {}, mode);
            out = profile;
            return false;
        }
        profile = quadro_parse_config_files(fetched.files, profile.mesh_names[index]);
    }
    profile.machine_id = target.machine_id;
    profile.fetched_at = into_u8(wxDateTime::Now().FormatISOCombined());
    profile.from_cache = false;
    if (!profile.ok) {
        const std::string code = profile.errors.empty() ? "PROFILE_SECTION_MISSING" : profile.errors.front().code;
        const std::string fallback = profile.errors.empty() ? std::string() : profile.errors.front().message;
        status = quadro_farm_error_label(code, fallback, mode);
        out = std::move(profile);
        return false;
    }
    quadro_farm_cache_store(profile);
    QuadroCalibRecord record;
    record.dev_id = profile.machine_id;
    record.fetched_at = profile.fetched_at;
    record.fingerprint = profile.fingerprint;
    record.mesh_name = profile.mesh_name;
    record.files = profile.source_files;
    record.stamps = quadro_calib_filter_stamps(fetched.stamps, quadro_calib_tracked_names(record.files));
    quadro_calib_cache_store(record);
    set_calib_status(QuadroCalibState::Current, target.machine_id, 100, profile.fetched_at);
    status = _L("Printer calibration downloaded") + " " + from_u8(profile.fetched_at);
    out = std::move(profile);
    return true;
}

std::string quadro_farm_gcode_stem(PartPlate* plate, const char* mode_tag, int copies)
{
    if (plate == nullptr)
        return {};
    if (mode_tag == nullptr || mode_tag[0] == '\0')
        mode_tag = "farm";

    Print* print = plate->fff_print();
    std::string stem;
    if (print != nullptr) {
        try {
            stem = print->output_filename();
        } catch (const std::exception&) {
            stem.clear();
        }
    }
    stem = boost::filesystem::path(stem).filename().string();
    if (boost::iends_with(stem, ".gcode"))
        stem.resize(stem.size() - 6);

    std::string duration;
    if (print != nullptr && !print->print_statistics().estimated_normal_print_time.empty())
        duration = short_time(print->print_statistics().estimated_normal_print_time);
    if (duration.empty() && plate->get_slice_result() != nullptr) {
        const float slice_time = plate->get_slice_result()->print_statistics.modes[0].time;
        if (slice_time > 0.f)
            duration = short_time(get_time_dhms(slice_time));
    }

    std::string model = stem;
    if (!duration.empty() && stem.size() > duration.size() + 1 &&
        stem.compare(stem.size() - duration.size(), duration.size(), duration) == 0 &&
        stem[stem.size() - duration.size() - 1] == '_') {
        const std::string prefix = stem.substr(0, stem.size() - duration.size() - 1);
        const auto split = prefix.rfind('_');
        model = split == std::string::npos ? prefix : prefix.substr(0, split);
    }
    if (model.empty())
        model = "print";

    std::string filament = "pla";
    if (print != nullptr && !print->config().filament_type.values.empty() &&
        !print->config().filament_type.values.front().empty())
        filament = print->config().filament_type.values.front();
    else if (wxGetApp().preset_bundle != nullptr) {
        if (const auto* types = wxGetApp().preset_bundle->full_config().option<ConfigOptionStrings>("filament_type")) {
            if (!types->values.empty() && !types->values.front().empty())
                filament = types->values.front();
        }
    }

    if (copies < 1) {
        copies = plate->get_quadro_farm_count();
        const QuadroFarmJob job = quadro_farm_get_job();
        if (job.plan.count > 0)
            copies = job.plan.count;
        if (copies < 1)
            copies = 4;
    }

    auto clean = [](std::string value) {
        boost::algorithm::to_lower(value);
        for (char& ch : value) {
            if (ch == ' ' || ch == '<' || ch == '>' || ch == '[' || ch == ']' || ch == ':' ||
                ch == '/' || ch == '\\' || ch == '|' || ch == '?' || ch == '*' || ch == '"')
                ch = '_';
        }
        return value;
    };

    std::string name = clean(model) + "_" + clean(filament) + "_" + mode_tag + "_x" + std::to_string(copies);
    if (!duration.empty()) {
        std::string pretty;
        duration = clean(duration);
        for (size_t i = 0; i < duration.size(); ++i) {
            if (i > 0 && std::isdigit(static_cast<unsigned char>(duration[i])) &&
                (duration[i - 1] == 'd' || duration[i - 1] == 'h' || duration[i - 1] == 'm'))
                pretty += '_';
            pretty += duration[i];
        }
        name += "_" + pretty;
    }
    return name;
}

bool quadro_farm_export_needs_reslice()
{
    const std::string slice_fp = quadro_calib_slice_fingerprint();
    if (slice_fp.empty())
        return false;
    const QuadroFarmJob job = quadro_farm_get_job();
    std::string printer_fp = job.profile.fingerprint;
    if (printer_fp.empty() && !job.profile.machine_id.empty()) {
        QuadroCalibRecord record;
        if (quadro_calib_cache_load(job.profile.machine_id, record))
            printer_fp = record.fingerprint;
    }
    const std::string selected = quadro_selected_printer_id();
    if (!selected.empty() && !quadro_calib_slice_dev_id().empty() && selected != quadro_calib_slice_dev_id())
        return true;
    return quadro_calib_export_blocked(slice_fp, printer_fp);
}

bool quadro_pull_machine_profile(wxWindow* parent, QuadroMachineProfile& out, wxString& status)
{
    const QuadroFarmFetchTarget target = quadro_farm_fetch_target();
    quadro_calib_clear_unreachable(target.machine_id);
    const QuadroFarmFetchResult fetched = quadro_farm_fetch_files(target, true);
    return quadro_farm_apply_fetch(parent, target, fetched, out, status);
}

}} // namespace Slic3r::GUI
