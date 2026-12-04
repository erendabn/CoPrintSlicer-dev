#include "ProgressBar.hpp"
#include <wx/dc.h>
#include "../I18N.hpp"
#include <algorithm>
#include <wx/dcbuffer.h>
#include <wx/dcclient.h>
#include <wx/dcgraph.h>
#include <wx/event.h>
#include <wx/gdicmn.h>
#include <wx/string.h>
#include "Label.hpp"



wxDEFINE_EVENT(wxCUSTOMEVT_SET_TEMP_FINISH, wxCommandEvent);
BEGIN_EVENT_TABLE(ProgressBar, wxWindow)
EVT_PAINT(ProgressBar::paintEvent)
END_EVENT_TABLE()

ProgressBar::ProgressBar(wxWindow *parent, wxWindowID id, int max, const wxPoint &pos, const wxSize &size, bool shown)
{
    m_shownumber = shown;
    SetBackgroundColour(wxColour(255,255,255));

    if (size.y >= miniHeight) {
        m_miniHeight = size.y;
    } else {
        m_miniHeight = miniHeight;
    }

    m_max = max;
    m_radius = m_miniHeight / 2;
    wxSize temp_size(size.x, m_miniHeight);

    SetFont(Label::Head_12);
    create(parent, id, pos, temp_size);
}


ProgressBar::~ProgressBar() {}


void ProgressBar::create(wxWindow *parent, wxWindowID id, const wxPoint &pos,  wxSize &size)
{
    wxWindow::Create(parent, id, pos, size);
    SetBackgroundStyle(wxBG_STYLE_PAINT);
    SetDoubleBuffered(true);
    // m_static_info = new wxStaticText(this, wxID_ANY,wxT(""),wxPoint(this->padding, 20), wxSize(GetSize().GetWidth() - this->padding * 3, -1), wxST_ELLIPSIZE_END);
    // m_static_info->Wrap(-1);

   /* wxBoxSizer *m_sizer_body  = new wxBoxSizer(wxHORIZONTAL);

     auto m_progress_bk = new StaticBox(this, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxTAB_TRAVERSAL);
     m_progress_bk->SetBackgroundColour(wxColour(238, 130, 238));
     StateColor btn_bg_green(std::pair<wxColour, int>(wxColour(0, 137, 123), StateColor::Pressed), std::pair<wxColour, int>(wxColour(38, 166, 154), StateColor::Hovered),
                             std::pair<wxColour, int>(wxColour(0, 150, 136), StateColor::Normal));

     wxBoxSizer *m_sizer_progress= new wxBoxSizer(wxHORIZONTAL);

     auto m_progress = new wxPanel(m_progress_bk, wxID_ANY, wxDefaultPosition, wxSize(50, -1), wxTAB_TRAVERSAL);
     m_progress->SetBackgroundColour(wxColour(128, 0, 255));

     m_sizer_progress->Add(m_progress, 0, wxEXPAND, 0);

     m_progress_bk->SetSizer(m_sizer_progress);
     m_progress_bk->Layout();
     m_sizer_progress->Fit(m_progress_bk);
     m_sizer_body->Add(m_progress_bk, 1, wxEXPAND, 0);

     this->SetSizer(m_sizer_body);
     this->Layout();*/
}


void ProgressBar::SetRadius(double radius) {
    m_radius = radius;
    Refresh();
}

void ProgressBar::SetPadding(int padding)
{
    m_padding = std::max(0, padding);
    Refresh();
}

void ProgressBar::SetProgressForedColour(wxColour colour)
{
    m_progress_background_colour = colour;
    Refresh();
}

void ProgressBar::SetProgressBackgroundColour(wxColour colour)
{
    m_progress_colour = colour;
     Refresh();
}

void ProgressBar::Rescale()
{
    ;
}

void ProgressBar::ShowNumber(bool shown)
{
    m_shownumber = shown;
    Refresh();
}

void ProgressBar::Disable(wxString text)
{
    if (m_disable) return;
    m_disable_text = text;
    m_disable = true;
    Refresh();
}

void ProgressBar::SetValue(int step)
{
    m_disable = false;
    SetProgress(step);
}

void ProgressBar::Reset()
{
    m_step = 0;
    SetValue(0);
}

void ProgressBar::SetProgress(int step)
{
    if (step < 0) return;
    step = std::min(step, m_max);
    if (m_disable == false && m_step == step)
    {
        return;
    }

    m_disable = false;
    m_step = step;
    Refresh();
}


void ProgressBar::SetMinSize(const wxSize &size)
{
    if (size.y >= miniHeight) {
        m_miniHeight = size.y;
    } else {
        return;
    }

    m_radius = m_miniHeight / 2.4;
    wxWindow::SetMinSize({size.x, m_miniHeight});
    // SetSize(size);
    SetRadius(m_radius);
}


void ProgressBar::paintEvent(wxPaintEvent &evt)
{
#ifdef __WXMSW__
    wxAutoBufferedPaintDC dc(this);
    render(dc);
#else
    wxPaintDC dc(this);
    wxGCDC gcdc(dc);
    doRender(gcdc);
#endif
}

void ProgressBar::render(wxDC &dc)
{
    wxSize size = GetSize();
    if (size.x <= 0 || size.y <= 0)
        return;

    wxBitmap bmp(size.x, size.y);
    wxMemoryDC memdc;
    memdc.SelectObject(bmp);
    memdc.SetBackground(wxBrush(GetBackgroundColour()));
    memdc.Clear();

    {
        wxGCDC gcdc(memdc);
        doRender(gcdc);
    }

    memdc.SelectObject(wxNullBitmap);
    dc.DrawBitmap(bmp, 0, 0);
}

void ProgressBar::doRender(wxDC &dc)
{
    const int step = std::min(m_step, m_max);
    wxSize size = GetSize();
    dc.SetBackground(wxBrush(GetBackgroundColour()));
    dc.Clear();

    // wx DrawRoundedRectangle distorts when radius exceeds half the smaller side (pill / pinched ends).
    const double max_outer_r = std::max(0.0, std::min(static_cast<double>(size.x), static_cast<double>(size.y)) / 2.0);
    const double corner_r     = std::min(static_cast<double>(m_radius), max_outer_r);

    // Outer border
    dc.SetPen(wxPen(m_progress_background_colour, FromDIP(1)));
    dc.SetBrush(wxBrush(m_progress_background_colour));
    if (corner_r == 0) {
        dc.DrawRectangle(0, 0, size.x, size.y);
    } else {
        dc.DrawRoundedRectangle(0, 0, size.x, size.y, corner_r);
    }

    // Inner track: inset by pad pixels on all sides
    int pad = m_padding;
    int inner_x = pad;
    int inner_y = pad;
    int inner_w = size.x - 2 * pad;
    int inner_h = size.y - 2 * pad;
    double inner_r = (corner_r > pad) ? (corner_r - pad) : 0.0;
    if (inner_w > 0 && inner_h > 0) {
        const double max_inner_r = std::max(0.0, std::min(static_cast<double>(inner_w), static_cast<double>(inner_h)) / 2.0);
        inner_r = std::min(inner_r, max_inner_r);
    }

    if (inner_w > 0 && inner_h > 0) {
        // Draw the empty track with the window background color.
        const wxColour track_colour = GetBackgroundColour();
        dc.SetPen(wxPen(track_colour, 1));
        dc.SetBrush(wxBrush(track_colour));
        if (inner_r == 0) {
            dc.DrawRectangle(inner_x, inner_y, inner_w, inner_h);
        } else {
            dc.DrawRoundedRectangle(inner_x, inner_y, inner_w, inner_h, inner_r);
        }

        wxColour fill_colour = m_disable ? m_progress_colour_disable : m_progress_colour;
        m_proportion = float(inner_w * float(step) / float(m_max));
        if (m_proportion < inner_r * 2 && m_proportion != 0) { m_proportion = (float)(inner_r * 2); }

        if (m_proportion > 0) {
            dc.SetPen(wxPen(fill_colour, 1));
            dc.SetBrush(wxBrush(fill_colour));
            if (inner_r == 0) {
                dc.DrawRectangle(inner_x, inner_y, (int)m_proportion, inner_h);
            } else {
                dc.DrawRoundedRectangle(inner_x, inner_y, (int)m_proportion, inner_h, inner_r);
            }
        }
    }

    if (m_disable) {
        dc.SetFont(::Label::Head_12);
        auto textSize = dc.GetMultiLineTextExtent(m_disable_text);
        dc.SetTextForeground(wxColour(144, 144, 144));
        auto pt = wxPoint();
        pt.x = (size.x - textSize.x) / 2;
        pt.y = (size.y - textSize.y) / 2;
        dc.DrawText(m_disable_text, pt);
    } else if (m_shownumber) {
        auto text = wxString::Format("%d%%", step);
        dc.SetFont(GetFont());
        auto textSize = dc.GetMultiLineTextExtent(text);
        dc.SetTextForeground(wxColour("#7891A3"));
        auto pt = wxPoint();
        pt.x = size.x - textSize.x - FromDIP(8);
        pt.y = (size.y - textSize.y) / 2;
        dc.DrawText(text, pt);
    }
}


void ProgressBar::DoSetSize(int x, int y, int width, int height, int sizeFlags)
{
    wxWindow::DoSetSize(x, y, width, height, sizeFlags);
}
