#pragma once

#include "../../libslic3r/QuadroFarm.hpp"
#include "../../libslic3r/QuadroCopy.hpp"
#include "../../libslic3r/QuadroCalibCache.hpp"

#include <wx/panel.h>
#include <wx/string.h>
#include <wx/timer.h>

#include <functional>
#include <map>
#include <string>
#include <vector>

class Button;
class PopupWindow;
class ProgressBar;
class ScalableButton;
class StaticBox;
class Label;
class TextInput;
class wxSizer;
class wxStaticBitmap;
class wxStaticText;

namespace Slic3r { namespace GUI {

class PartPlate;

class QuadroModeBar : public wxPanel
{
public:
    QuadroModeBar(wxWindow* parent);

    void sync(QuadroProductionMode mode, const wxString& summary, const wxString& printer,
              bool printer_online, const wxString& calib, bool enabled);
    void set_mode_handler(std::function<void(QuadroProductionMode)> handler) { m_on_mode = std::move(handler); }

private:
    void select(QuadroProductionMode mode, bool notify);
    void open_iqex_popup();
    void refresh_labels();

    Button* m_normal{nullptr};
    Button* m_iqex{nullptr};
    wxStaticText* m_summary{nullptr};
    wxPanel* m_dot{nullptr};
    wxStaticText* m_printer{nullptr};
    PopupWindow* m_popup{nullptr};
    QuadroProductionMode m_mode{QuadroProductionMode::Normal};
    bool m_internal{false};
    wxString m_calib;
    std::function<void(QuadroProductionMode)> m_on_mode;
};

class QuadroPrinterBox : public wxPanel
{
public:
    QuadroPrinterBox(wxWindow* parent);
    ~QuadroPrinterBox() override;
    void refresh();
    void set_refresh_handler(std::function<void(bool force)> handler) { m_on_refresh = std::move(handler); }
    void set_printer_handler(std::function<void()> handler) { m_on_printer = std::move(handler); }

private:
    void open_printer_popup();

    StaticBox* m_picker{nullptr};
    wxPanel* m_picker_dot{nullptr};
    wxStaticText* m_picker_name{nullptr};
    wxStaticText* m_picker_ip{nullptr};
    wxStaticText* m_picker_arrow{nullptr};
    wxStaticBitmap* m_calib_icon{nullptr};
    wxStaticText* m_calib{nullptr};
    ProgressBar* m_progress{nullptr};
    ScalableButton* m_refresh{nullptr};
    Button* m_action{nullptr};
    PopupWindow* m_popup{nullptr};
    wxTimer* m_timer{nullptr};
    std::string m_seen_dev_id;
    std::function<void(bool force)> m_on_refresh;
    std::function<void()> m_on_printer;
};

class QuadroFarmBox : public wxPanel
{
public:
    QuadroFarmBox(wxWindow* parent);
    void sync(int count, int fit_count, const wxString& unit, const wxString& plate, const wxString& foundation,
              bool foundation_warn, bool estimated, const wxString& note, bool empty_plate,
              QuadroProductionMode mode = QuadroProductionMode::Farm);
    void set_count_handler(std::function<void(int)> handler) { m_on_count = std::move(handler); }

private:
    void apply_count(int count);
    void commit_count_text();
    void refresh_count_buttons();
    void set_expanded(bool expanded, bool persist);

    StaticBox* m_title{nullptr};
    ScalableButton* m_title_icon{nullptr};
    Label* m_title_label{nullptr};
    wxPanel* m_content{nullptr};
    wxSizer* m_copies{nullptr};
    QuadroProductionMode m_mode{QuadroProductionMode::Farm};
    wxStaticText* m_estimated{nullptr};
    wxStaticText* m_note{nullptr};
    Button* m_minus{nullptr};
    Button* m_plus{nullptr};
    TextInput* m_count{nullptr};
    Button* m_maximum{nullptr};
    wxStaticText* m_unit{nullptr};
    wxStaticText* m_plate{nullptr};
    wxStaticText* m_foundation{nullptr};
    int m_count_value{4};
    int m_fit_count{0};
    bool m_empty_plate{false};
    bool m_expanded{true};
    bool m_internal{false};
    std::function<void(int)> m_on_count;
};

// Downloads printer.cfg, its includes and bed_pin_offsets.json from the selected Quadro.
// Falls back to the last successful download when the machine is offline.
bool quadro_pull_machine_profile(wxWindow* parent, QuadroMachineProfile& out, wxString& status);

struct QuadroFarmFetchTarget
{
    std::string machine_id;
    std::string base_url;
    std::string api_key;
};

struct QuadroFarmFetchResult
{
    std::map<std::string, std::string> files;
    std::vector<QuadroCalibFileStamp> stamps;
    QuadroMachineProfile cached;
    bool have_cache = false;
    bool downloaded = false;
    bool fresh = false;
    bool unreachable = false;
};

struct QuadroSavedPrinter
{
    std::string dev_id;
    std::string name;
    std::string ip;
    bool        online = false;
};

// Saved or connected printers from the Device tab list. Does not add a printer.
std::vector<QuadroSavedPrinter> quadro_saved_printers();
std::string quadro_selected_printer_id();
// Selects an already listed printer. Prepare and Device share this selection.
bool quadro_select_printer(const std::string& dev_id);

// Main thread: copy the selected machine address. Network stays off this call.
QuadroFarmFetchTarget quadro_farm_fetch_target();
// Worker thread: freshness check, then download only when stamps differ or force is set.
QuadroFarmFetchResult quadro_farm_fetch_files(const QuadroFarmFetchTarget& target, bool force = false);
// Main thread: parse, ask for a mesh when several are saved, and store a successful download.
bool quadro_farm_apply_fetch(wxWindow* parent, const QuadroFarmFetchTarget& target, const QuadroFarmFetchResult& fetched,
                             QuadroMachineProfile& out, wxString& status,
                             QuadroProductionMode mode = QuadroProductionMode::Farm);

// After a freshness check: true when Farm G-code must be sliced again before export.
bool quadro_farm_export_needs_reslice();

// G-code stem without ".gcode": <model>_<filament>_<mode>_x<copies>_<duration>.
// Default mode "farm" and copies 0 keep the Farm name: copies come from the plate and job.
std::string quadro_farm_gcode_stem(PartPlate* plate, const char* mode_tag = "farm", int copies = 0);

// Translated quadro_mode_title().
wxString quadro_mode_title_label(QuadroProductionMode mode);
wxString quadro_farm_error_label(const std::string& code, const std::string& fallback,
                                 QuadroProductionMode mode = QuadroProductionMode::Farm);
wxString quadro_calib_status_text();

}} // namespace Slic3r::GUI
