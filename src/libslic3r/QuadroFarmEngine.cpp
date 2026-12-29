#include "QuadroFarm.hpp"

// Studio evaluates each IEEE operation separately. The default contraction of
// multiply-add into FMA changes a few commanded X values by 1 ulp, which is
// enough to flip a 4-decimal G-code digit.
#pragma STDC FP_CONTRACT OFF

#include <boost/log/trivial.hpp>
#include <boost/nowide/fstream.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <vector>

namespace Slic3r {
namespace {

constexpr double kRetractTol = 5e-5;
constexpr double kPi = 3.14159265358979323846;

std::string py_fixed(double v, int nd)
{
    std::ostringstream out;
    out.setf(std::ios::fixed);
    out.precision(nd);
    out << v;
    std::string text = out.str();
    if (!text.empty() && text.front() == '-') {
        bool nonzero = false;
        for (char c : text)
            if (c >= '1' && c <= '9')
                nonzero = true;
        if (!nonzero)
            text.erase(text.begin());
    }
    return text;
}

std::string py_feed(double f)
{
    std::string text = py_fixed(f, 3);
    while (!text.empty() && text.back() == '0')
        text.pop_back();
    if (!text.empty() && text.back() == '.')
        text.pop_back();
    return text;
}

double flow_area(double h, double w)
{
    return (w - h * (1.0 - kPi / 4.0)) * h;
}

double clampd(double v, double lo, double hi)
{
    return std::max(lo, std::min(hi, v));
}

struct Diag
{
    std::string code;
    std::string severity;
    std::string message;
};

struct Diags
{
    std::vector<Diag> items;
    void error(const std::string& code, const std::string& message) { items.push_back({code, "error", message}); }
    void warning(const std::string& code, const std::string& message) { items.push_back({code, "warning", message}); }
    bool ok() const
    {
        for (const Diag& d : items)
            if (d.severity == "error")
                return false;
        return true;
    }
    std::string first_error() const
    {
        for (const Diag& d : items)
            if (d.severity == "error")
                return d.message;
        return {};
    }
    std::string all_errors() const
    {
        std::string text;
        for (const Diag& d : items) {
            if (d.severity != "error")
                continue;
            if (!text.empty())
                text += "\n";
            text += d.message;
        }
        return text;
    }
    bool only_errors(const std::string& code) const
    {
        bool any = false;
        for (const Diag& d : items) {
            if (d.severity != "error")
                continue;
            any = true;
            if (d.code != code)
                return false;
        }
        return any;
    }
    bool has_error(const std::string& code) const
    {
        for (const Diag& d : items)
            if (d.severity == "error" && d.code == code)
                return true;
        return false;
    }
};

struct Move
{
    int line = 0;
    double x0 = 0, y0 = 0, z0 = 0, x = 0, y = 0, z = 0, e = 0, f = 0;
    std::string kind;
    double width = 0;
    std::string ftype;
    double accel = 0, accel_to_decel = 0;
    bool has_accel = false, has_decel = false;
    double xy_len() const { return std::hypot(x - x0, y - y0); }
};

struct Cmd
{
    int line = 0;
    std::string text;
    std::string kind;
};

struct Item
{
    bool move = false;
    Move mv;
    Cmd cmd;
};

struct Block
{
    int layer = 0;
    double z = 0;
    double height = 0;
    std::vector<Item> items;
    double deretract = 0;
    double deretract_f = 0;
    std::string accel_at_start;
    double fan_at_start = 0;
    double start_x = 0, start_y = 0;
    double end_x = 0, end_y = 0;
    double retract_at_end = 0;
    int trailer_index = -1;
    std::vector<Move> moves() const
    {
        std::vector<Move> out;
        for (const Item& it : items)
            if (it.move)
                out.push_back(it.mv);
        return out;
    }
};

struct SliceModel
{
    std::map<std::string, std::string> raw_config;
    std::map<std::string, double> config;
    std::string printable_area;
    std::map<std::string, std::string> start_params;
    double initial_retract = 0;
    std::vector<Block> blocks;
    std::map<int, std::vector<Cmd>> gap_events;
    double pressure_advance = 0;
    bool has_pa = false;
    double nozzle_temp = 0;
    double bed_temp = 0;
    double bbox_extrude[4]{};
    double bbox_motion[4]{};
    std::vector<std::pair<double, double>> hull;
    int layer_count() const { return (int)blocks.size(); }
};

struct ESlot
{
    int index = 0, col = 0, row = 0;
    double cx = 0, cy = 0, dx = 0, dy = 0;
};

struct PlanOpt
{
    int count = 40;
    std::string preset = "auto";
    double min_gap = 2;
    int foundation_layers = 5;
    double standby_temp = 140;
    double travel_clearance = 1;
    double park_clearance = 5;
    double start_z = 8;
    double max_segment = 4;
    double lin_tol = 0.001;
    double min_segment = 0.25;
    double h_min_ratio = 0.2;
    double h_max_ratio = 0.75;
    double purge_length = 100;
    double purge_e_per_mm = 0.15;
    double purge_feed = 900;
    double purge_step = 2;
    double purge_edge_margin = 10;
    double purge_lane_gap = 0.7;
    double head_margin = 5;
    double park_margin = 0;
    double parallel_speed = 350;
    double park_accel = 7000;
    double lift_feed = 1000;
    double descend_feed = 600;
    double outlier_threshold = 0.25;
    std::vector<int> heads{0, 1, 2, 3};
    bool timed_preheat = false;
    bool omit_pa_when_unset = true;
    bool mirror = false;
    std::string title = quadro_mode_title(QuadroProductionMode::Farm);
};

struct FarmPlan
{
    PlanOpt o;
    std::vector<ESlot> slots;
    double sync_pitch = 0;
    std::array<std::array<double, 3>, 4> offsets{};
    std::vector<double> layer_z;
    int foundation_layers = 5;
    std::array<double, 4> park_home{};
    std::array<double, 4> left_stack{};
    std::array<double, 4> right_stack{};
    struct Purge { double x0 = 0, x1 = 0, y = 0; };
    std::array<Purge, 4> purge{};
    std::array<double, 4> copy_delta{};
    double mirror_axis = 0;
    const QuadroBedMesh* mesh = nullptr;
    const QuadroMachineProfile* profile = nullptr;

    double S(int t, double x, double y) const
    {
        const auto& o = offsets[t];
        const double sx = (this->o.mirror && t == 1) ? (2.0 * mirror_axis - x) : (x + sync_pitch * t);
        return mesh->z(sx, y - o[1]) + o[2];
    }
    double mid(double x, double y) const
    {
        double lo = 1e300, hi = -1e300;
        for (int t : o.heads) {
            const double v = S(t, x, y);
            lo = std::min(lo, v);
            hi = std::max(hi, v);
        }
        return 0.5 * (hi + lo);
    }
    double zbase(int L, int t, double x, double y, bool t_none) const
    {
        const int F = foundation_layers;
        const double zL = L >= 1 ? layer_z[L - 1] : 0;
        if (L <= 0)
            return S(t, x, y);
        if (L > F || t_none)
            return zL + mid(x, y);
        const double z1 = layer_z[0];
        const double zF = layer_z[F - 1];
        const double s = S(t, x, y);
        if (F == 1)
            return zF + mid(x, y);
        const double frac = (zL - z1) / (zF - z1);
        return z1 + s + frac * ((zF + mid(x, y)) - (z1 + s));
    }
    double thickness(int L, int t, double x, double y) const
    {
        if (L > foundation_layers)
            return layer_z[L - 1] - (L >= 2 ? layer_z[L - 2] : 0);
        return zbase(L, t, x, y, false) - zbase(L - 1, t, x, y, false);
    }
    std::pair<double, double> cmd_xy(int t, const ESlot& slot, double sx, double sy, bool copy) const
    {
        const double x = sx + slot.dx;
        const double y = sy + slot.dy;
        if (copy)
            return {x, y};
        if (o.mirror && t == 1)
            return {2.0 * mirror_axis - x + offsets[1][0], y};
        return {x + sync_pitch * t + offsets[t][0], y};
    }
};

// --- mesh (mesh.py) -------------------------------------------------------

double mesh_at(const std::vector<double>& m, int cols, int x, int y)
{
    return m[y * cols + x];
}

bool QuadroBedMesh_ctl(const std::vector<double>& row, int x, int mult, int count, std::array<double, 5>& p, std::string& error)
{
    const int last = count - 1 - mult;
    if (x < mult) {
        p = {row[0], row[0], row[mult], row[2 * mult], x / (double)mult};
        return true;
    }
    if (x > last) {
        p = {row[last - mult], row[last], row[last + mult], row[last + mult], (x - last) / (double)mult};
        return true;
    }
    for (int i = mult; i < last; i += mult) {
        if (i < x && x < i + mult) {
            p = {row[i - mult], row[i], row[i + mult], row[i + 2 * mult], (x - i) / (double)mult};
            return true;
        }
    }
    error = "bed mesh: error finding control points";
    return false;
}

double mesh_spline(const std::array<double, 5>& p, double tension)
{
    const double t = p[4];
    const double t2 = t * t;
    const double t3 = t2 * t;
    const double m1 = tension * (p[2] - p[0]);
    const double m2 = tension * (p[3] - p[1]);
    return p[1] * (2 * t3 - 3 * t2 + 1) + p[2] * (-2 * t3 + 3 * t2) + m1 * (t3 - 2 * t2 + t) + m2 * (t3 - t2);
}

} // namespace

bool QuadroBedMesh::build(std::string& error)
{
    if (x_count < 2 || y_count < 2 || (int)points.size() < x_count * y_count) {
        error = "bed mesh point matrix does not match x_count/y_count";
        return false;
    }
    for (double v : points) {
        if (!std::isfinite(v)) {
            error = "bed mesh contains a non-finite value";
            return false;
        }
    }
    if (algo != "bicubic" && algo != "lagrange" && algo != "direct") {
        error = "unsupported bed mesh algorithm";
        return false;
    }
    if (algo == "direct")
        x_pps = y_pps = 0;
    const int x_mult = x_pps + 1;
    const int y_mult = y_pps + 1;
    mx_count = (x_count - 1) * x_pps + x_count;
    my_count = (y_count - 1) * y_pps + y_count;
    x_dist = (max_x - min_x) / (mx_count - 1);
    y_dist = (max_y - min_y) / (my_count - 1);
    matrix.assign(mx_count * my_count, 0);
    for (int j = 0; j < my_count; ++j)
        for (int i = 0; i < mx_count; ++i)
            if ((i % x_mult) == 0 && (j % y_mult) == 0)
                matrix[j * mx_count + i] = points[(j / y_mult) * x_count + (i / x_mult)];
    if (algo == "direct")
        return true;
    if (algo == "bicubic") {
        if (x_count < 4 || y_count < 4) {
            error = "bicubic mesh needs at least 4x4 probe points";
            return false;
        }
        const double c = tension;
        for (int y = 0; y < my_count; ++y) {
            if (y % y_mult)
                continue;
            std::vector<double> row(mx_count);
            for (int x = 0; x < mx_count; ++x)
                row[x] = matrix[y * mx_count + x];
            for (int x = 0; x < mx_count; ++x) {
                if (x % x_mult == 0)
                    continue;
                std::array<double, 5> p{};
                if (!QuadroBedMesh_ctl(row, x, x_mult, mx_count, p, error))
                    return false;
                matrix[y * mx_count + x] = mesh_spline(p, c);
            }
        }
        for (int x = 0; x < mx_count; ++x) {
            std::vector<double> col(my_count);
            for (int y = 0; y < my_count; ++y)
                col[y] = matrix[y * mx_count + x];
            for (int y = 0; y < my_count; ++y) {
                if (y % y_mult == 0)
                    continue;
                std::array<double, 5> p{};
                if (!QuadroBedMesh_ctl(col, y, y_mult, my_count, p, error))
                    return false;
                matrix[y * mx_count + x] = mesh_spline(p, c);
            }
        }
        return true;
    }
    auto lag = [](const std::vector<double>& pts, double c, const std::function<double(int)>& getter) {
        double tot = 0;
        for (int i = 0; i < (int)pts.size(); ++i) {
            double n = 1, d = 1;
            for (int j = 0; j < (int)pts.size(); ++j)
                if (i != j) {
                    n *= c - pts[j];
                    d *= pts[i] - pts[j];
                }
            tot += getter(i) * n / d;
        }
        return tot;
    };
    std::vector<double> xpts, ypts;
    for (int i = 0; i < x_count; ++i)
        xpts.push_back(min_x + x_dist * i * x_mult);
    for (int j = 0; j < y_count; ++j)
        ypts.push_back(min_y + y_dist * j * y_mult);
    for (int i = 0; i < my_count; ++i) {
        if (i % y_mult)
            continue;
        for (int j = 0; j < mx_count; ++j)
            if (j % x_mult)
                matrix[i * mx_count + j] = lag(xpts, min_x + x_dist * j, [&](int k) { return matrix[i * mx_count + k * x_mult]; });
    }
    for (int i = 0; i < mx_count; ++i)
        for (int j = 0; j < my_count; ++j)
            if (j % y_mult)
                matrix[j * mx_count + i] = lag(ypts, min_y + y_dist * j, [&](int k) { return matrix[(k * y_mult) * mx_count + i]; });
    return true;
}

double QuadroBedMesh::z(double x, double y) const
{
    if (matrix.empty() || mx_count < 2 || my_count < 2)
        return 0;
    auto index = [](double coord, double lo, int cnt, double dist) {
        int idx = (int)std::floor((coord - lo) / dist);
        idx = std::max(0, std::min(idx, cnt - 2));
        double t = (coord - (lo + dist * idx)) / dist;
        return std::pair<double, int>(clampd(t, 0, 1), idx);
    };
    const auto [tx, xi] = index(x, min_x, mx_count, x_dist);
    const auto [ty, yi] = index(y, min_y, my_count, y_dist);
    const double z0 = (1 - tx) * matrix[yi * mx_count + xi] + tx * matrix[yi * mx_count + xi + 1];
    const double z1 = (1 - tx) * matrix[(yi + 1) * mx_count + xi] + tx * matrix[(yi + 1) * mx_count + xi + 1];
    return (1 - ty) * z0 + ty * z1;
}

namespace {

bool keep_input = false;

std::map<std::string, double> words_of(const std::string& code)
{
    std::map<std::string, double> out;
    size_t i = 0;
    while (i < code.size()) {
        if (!std::isalpha(static_cast<unsigned char>(code[i]))) {
            ++i;
            continue;
        }
        const char key = (char)std::toupper(static_cast<unsigned char>(code[i]));
        size_t j = i + 1;
        while (j < code.size() && std::isspace(static_cast<unsigned char>(code[j])))
            ++j;
        const size_t num = j;
        if (j < code.size() && (code[j] == '+' || code[j] == '-'))
            ++j;
        bool digit = false;
        bool dot = false;
        while (j < code.size()) {
            if (std::isdigit(static_cast<unsigned char>(code[j]))) {
                digit = true;
                ++j;
            } else if (!dot && code[j] == '.') {
                dot = true;
                ++j;
            } else {
                break;
            }
        }
        if (!digit) {
            i = num > i + 1 ? num : i + 1;
            continue;
        }
        out[std::string(1, key)] = std::strtod(code.c_str() + num, nullptr);
        i = j;
    }
    return out;
}

std::string first_word(const std::string& code)
{
    std::istringstream in(code);
    std::string w;
    in >> w;
    return w;
}

std::string upper_copy(std::string s)
{
    for (char& c : s)
        c = (char)std::toupper(static_cast<unsigned char>(c));
    return s;
}

double cfg_first(const std::map<std::string, std::string>& cfg, const std::string& key, double fallback)
{
    auto it = cfg.find(key);
    if (it == cfg.end() || it->second.empty())
        return fallback;
    return std::strtod(it->second.c_str(), nullptr);
}

std::string head_count_word(int heads)
{
    if (heads == 2)
        return "two";
    if (heads == 4)
        return "four";
    return std::to_string(heads);
}

bool load_slice(const std::string& path, SliceModel& model, Diags& diags,
                const std::string& title = quadro_mode_title(QuadroProductionMode::Farm), int head_count = 4)
{
    const std::string heads_word = head_count_word(head_count);
    boost::nowide::ifstream in(path, std::ios::binary);
    if (!in) {
        diags.error("SLICE_MISSING", "cannot read sliced G-code");
        return false;
    }
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (text.size() > 256u * 1024u * 1024u) {
        diags.error("SLICE_TOO_LARGE", "input exceeds the size limit");
        return false;
    }
    std::vector<std::string> lines;
    {
        std::istringstream ss(text);
        std::string line;
        while (std::getline(ss, line)) {
            if (!line.empty() && line.back() == '\r')
                line.pop_back();
            lines.push_back(line);
        }
    }
    std::string generator;
    for (size_t i = 0; i < lines.size() && i < 50; ++i) {
        const std::string& l = lines[i];
        const std::string prefix = "; generated by ";
        if (l.rfind("; generated by ", 0) == 0 || l.rfind(";generated by ", 0) == 0) {
            std::string rest = l;
            auto at = rest.find("generated by");
            rest = rest.substr(at + std::string("generated by").size());
            while (!rest.empty() && std::isspace(static_cast<unsigned char>(rest.front())))
                rest.erase(rest.begin());
            std::istringstream ws(rest);
            std::string a, b;
            ws >> a >> b;
            generator = b.empty() ? a : a + " " + b;
            break;
        }
    }
    if (generator.rfind("CoPrintSlicer", 0) != 0)
        diags.error("SLICE_DIALECT", "unsupported or unknown slicer");
    int ex_start = -1, ex_end = -1, cf_start = -1, cf_end = -1;
    for (int i = 0; i < (int)lines.size(); ++i) {
        const std::string s = lines[i];
        // strip is exact in Python: l.strip()
        std::string t = s;
        while (!t.empty() && std::isspace(static_cast<unsigned char>(t.front())))
            t.erase(t.begin());
        while (!t.empty() && std::isspace(static_cast<unsigned char>(t.back())))
            t.pop_back();
        if (t == "; EXECUTABLE_BLOCK_START")
            ex_start = i;
        if (t == "; EXECUTABLE_BLOCK_END")
            ex_end = i;
        if (t == "; CONFIG_BLOCK_START")
            cf_start = i;
        if (t == "; CONFIG_BLOCK_END")
            cf_end = i;
    }
    if (ex_start < 0 || ex_end < 0) {
        diags.error("SLICE_DIALECT", "missing EXECUTABLE_BLOCK markers; not a Co Print Slicer export");
        return false;
    }
    if (cf_start < 0 || cf_end < 0) {
        diags.error("SLICE_CONFIG_MISSING", "missing slicer CONFIG_BLOCK; settings cannot be verified");
        return false;
    }
    std::map<std::string, std::string> cfg;
    for (int i = cf_start; i < cf_end; ++i) {
        const std::string& l = lines[i];
        if (l.rfind("; ", 0) == 0 && l.find(" = ") != std::string::npos) {
            std::string body = l.substr(2);
            auto eq = body.find(" = ");
            std::string k = body.substr(0, eq);
            std::string v = body.substr(eq + 3);
            while (!k.empty() && std::isspace(static_cast<unsigned char>(k.front())))
                k.erase(k.begin());
            while (!k.empty() && std::isspace(static_cast<unsigned char>(k.back())))
                k.pop_back();
            while (!v.empty() && std::isspace(static_cast<unsigned char>(v.back())))
                v.pop_back();
            if (!cfg.count(k))
                cfg[k] = v;
        }
    }
    auto need = [&](const std::string& key, bool present_ok, const std::string& msg) {
        if (!cfg.count(key)) {
            diags.error("SLICE_CONFIG_MISSING", "slicer setting " + key + " missing");
            return;
        }
        if (!present_ok)
            diags.error("SLICE_UNSUPPORTED_SETTING", key + " = " + cfg[key] + ": " + msg);
    };
    need("gcode_flavor", cfg.count("gcode_flavor") && cfg["gcode_flavor"] == "klipper", "only Klipper flavour is supported");
    need("use_relative_e_distances", cfg.count("use_relative_e_distances") && cfg["use_relative_e_distances"] == "1", "relative E (M83) is required");
    need("use_firmware_retraction", cfg.count("use_firmware_retraction") && cfg["use_firmware_retraction"] == "0", "firmware retraction (G10/G11) is not supported");
    // This slicer writes the enum names. Older exports wrote the bool as 0/1.
    const bool arc_off = cfg.count("enable_arc_fitting") &&
        (cfg["enable_arc_fitting"] == "0" || cfg["enable_arc_fitting"] == "disabled");
    need("enable_arc_fitting", arc_off, "arc fitting (G2/G3) is not supported");
    if (cfg.count("extruder_offset")) {
        bool ok = true;
        std::istringstream parts(cfg["extruder_offset"]);
        std::string part;
        while (std::getline(parts, part, ',')) {
            while (!part.empty() && std::isspace(static_cast<unsigned char>(part.front())))
                part.erase(part.begin());
            while (!part.empty() && std::isspace(static_cast<unsigned char>(part.back())))
                part.pop_back();
            if (part != "0x0")
                ok = false;
        }
        if (!ok)
            diags.error("SLICE_UNSUPPORTED_SETTING", "extruder_offset = " + cfg["extruder_offset"] + ": slicer extruder offsets must be zero");
    } else {
        diags.error("SLICE_CONFIG_MISSING", "slicer setting extruder_offset missing");
    }
    if (cfg.count("spiral_mode") && cfg["spiral_mode"] != "0")
        diags.error("SLICE_UNSUPPORTED_SETTING", "spiral_mode = " + cfg["spiral_mode"] + ": spiral vase mode is not supported");
    if (cfg.count("print_sequence") && cfg["print_sequence"] != "by layer")
        diags.error("SLICE_UNSUPPORTED_SETTING", "print_sequence = " + cfg["print_sequence"] + ": only by-layer print sequence is supported");

    const std::map<std::string, std::string> unsupported = {
        {"M600", "filament change pauses one head; " + heads_word + " synchronized heads cannot be paused per copy"},
        {"PAUSE", "a pause parks only the active toolhead; parked/COPY carriages are not handled"},
        {"RESUME", "resume restores a single-toolhead state"},
        {"M601", "pause: see PAUSE"},
        {"SET_RETRACTION", "firmware retraction parameters are not modelled (slicer retraction only)"},
        {"M207", "firmware retraction parameters are not modelled"},
        {"M220", "speed factor inside the print would change every copy's feedrates; not replicated"},
        {"M221", "flow factor inside the print would change E of every copy; not replicated"},
        {"SET_FAN_SPEED", "direct fan control would address one named fan, not the printing heads; use M106"},
        {"M900", "linear advance (Marlin) is not Klipper pressure advance"},
        {"SET_GCODE_OFFSET", "G-code offsets are owned by " + title + " (tool offsets are applied in coordinates)"},
        {"BED_MESH_CALIBRATE", "probing during the print is not allowed"},
        {"BED_MESH_PROFILE", "runtime mesh would be stacked on the embedded compensation"},
        {"G28", "homing inside the print would move all carriages"},
        {"G29", "probing during the print is not allowed"},
        {"G4", "dwell not supported in phase 1 (timing differs between heads)"},
        {"M400", "wait-for-moves inside model blocks is not supported in phase 1"},
        {"SET_DUAL_CARRIAGE", "carriage modes are owned by " + title},
        {"ACTIVATE_EXTRUDER", "extruder selection is owned by " + title},
        {"SYNC_EXTRUDER_MOTION", "extruder synchronisation is owned by " + title},
        {"QUADRO_PARALLEL_MOVE", "carriage parking is owned by " + title},
        {"TIMELAPSE_RENDER", "timelapse is not supported"},
    };

    double x = 0, y = 0, z = 0, f = 0, level = 0, width = 0, fan = 0;
    bool abs_xyz = true;
    int rel_e = -1;
    bool tool_selected = false, start_seen = false, end_seen = false;
    std::string accel, mode = "preamble";
    double accel_a = 0, accel_d = 0;
    bool has_a = false, has_d = false;
    int layer = 0, obj_markers = 0;
    double layer_z = 0;
    bool have_layer_z = false;
    double approach_de = 0, approach_de_f = 0;
    Block* cur = nullptr;
    Block pending;
    bool have_pending = false;
    double nozzle_temp = 0, bed_temp = 0;
    bool have_nozzle = false, have_bed = false, have_pa = false;
    double pa = 0;
    std::vector<Cmd> preamble_events, end_events;

    auto err = [&](const std::string& code, const std::string& msg) { diags.error(code, msg); };
    auto end_trailer = [&]() {
        if (cur)
            cur->retract_at_end = level;
        mode = "gap";
    };

    for (int i = ex_start + 1; i < ex_end; ++i) {
        std::string s = lines[i];
        while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front())))
            s.erase(s.begin());
        while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back())))
            s.pop_back();
        if (s.empty())
            continue;
        if (s[0] == ';') {
            std::string c = s.substr(1);
            while (!c.empty() && std::isspace(static_cast<unsigned char>(c.front())))
                c.erase(c.begin());
            if (s.rfind(";LAYER_CHANGE", 0) == 0) {
                if (mode == "approach" || mode == "block")
                    err("SLICE_STRUCTURE", "layer change inside an object block");
                ++layer;
                have_layer_z = false;
                if (mode == "preamble")
                    mode = "gap";
                model.gap_events[layer];
                continue;
            }
            if (s.rfind(";Z:", 0) == 0) {
                layer_z = std::strtod(s.c_str() + 3, nullptr);
                have_layer_z = true;
                continue;
            }
            if (s.rfind(";WIDTH:", 0) == 0) {
                width = std::strtod(s.c_str() + 7, nullptr);
                if (mode == "block" && cur)
                    cur->items.push_back(Item{false, {}, Cmd{i + 1, s, "comment"}});
                continue;
            }
            if (s.rfind(";TYPE:", 0) == 0) {
                if (mode == "block" && cur)
                    cur->items.push_back(Item{false, {}, Cmd{i + 1, s, "comment"}});
                continue;
            }
            if (c.rfind("printing object", 0) == 0) {
                ++obj_markers;
                if (mode != "gap" && mode != "trailer")
                    err("SLICE_STRUCTURE", "object start marker in unexpected place (" + mode + ")");
                if (mode == "trailer")
                    end_trailer();
                if (layer == 0 || !have_layer_z) {
                    err("SLICE_STRUCTURE", "object outside a layer");
                    continue;
                }
                if ((int)model.blocks.size() != layer - 1) {
                    err("SLICE_MULTI_OBJECT", "more than one object block in layer " + std::to_string(layer));
                    continue;
                }
                const double prev_z = model.blocks.empty() ? 0 : model.blocks.back().z;
                pending = Block{};
                pending.layer = layer;
                pending.z = layer_z;
                pending.height = std::round((layer_z - prev_z) * 1e6) / 1e6;
                pending.accel_at_start = accel;
                have_pending = true;
                approach_de = 0;
                approach_de_f = 0;
                mode = "approach";
                continue;
            }
            if (c.rfind("stop printing object", 0) == 0) {
                if (mode != "block" || !cur) {
                    err("SLICE_STRUCTURE", "object stop marker without object");
                    continue;
                }
                mode = "trailer";
                cur->trailer_index = (int)cur->items.size();
                continue;
            }
            if (s.rfind(";WIPE_START", 0) == 0 || s.rfind(";WIPE_END", 0) == 0) {
                if ((mode == "block" || mode == "trailer") && cur)
                    cur->items.push_back(Item{false, {}, Cmd{i + 1, s, "marker"}});
                continue;
            }
            continue;
        }
        std::string code = s;
        auto semi = code.find(';');
        if (semi != std::string::npos)
            code = code.substr(0, semi);
        while (!code.empty() && std::isspace(static_cast<unsigned char>(code.back())))
            code.pop_back();
        if (code.empty())
            continue;
        const std::string head = upper_copy(first_word(code));
        if (head == "G1" || head == "G0") {
            auto w = words_of(code.substr(head.size()));
            for (const auto& kv : w) {
                if (std::string("XYZEF").find(kv.first) == std::string::npos)
                    err("SLICE_UNSUPPORTED_GCODE", "unsupported G1 parameter(s) " + kv.first);
            }
            if (!abs_xyz || rel_e != 1)
                err("SLICE_MODE", "motion before G90/M83 established absolute XYZ + relative E");
            const double nx = w.count("X") ? w["X"] : x;
            const double ny = w.count("Y") ? w["Y"] : y;
            const double nz = w.count("Z") ? w["Z"] : z;
            const double nf = w.count("F") ? w["F"] : f;
            const double e = w.count("E") ? w["E"] : 0;
            const bool xy = std::abs(nx - x) > 1e-9 || std::abs(ny - y) > 1e-9;
            const bool zc = std::abs(nz - z) > 1e-9;
            if (!xy && !zc && (!w.count("E") || e == 0)) {
                f = nf;
                x = nx;
                y = ny;
                z = nz;
                continue;
            }
            std::string kind;
            if (xy && e > 0)
                kind = "extrude";
            else if (xy && e < 0)
                kind = "wipe";
            else if (xy)
                kind = "travel";
            else if (zc && e == 0)
                kind = "zmove";
            else if (zc)
                kind = "zmove_e";
            else if (e > 0)
                kind = "deretract";
            else
                kind = "retract";
            Move mv;
            mv.line = i + 1;
            mv.x0 = x;
            mv.y0 = y;
            mv.z0 = z;
            mv.x = nx;
            mv.y = ny;
            mv.z = nz;
            mv.e = e;
            mv.f = nf;
            mv.kind = kind;
            mv.width = width;
            mv.accel = accel_a;
            mv.accel_to_decel = accel_d;
            mv.has_accel = has_a;
            mv.has_decel = has_d;
            if (kind == "zmove_e")
                err("SLICE_UNSUPPORTED_GCODE", "combined Z + E move without XY is not supported");
            if (mode == "preamble") {
                if (kind == "retract")
                    model.initial_retract += -e;
                else if (kind == "deretract")
                    model.initial_retract -= e;
                else
                    err("SLICE_UNKNOWN_MOTION", "XY/Z motion before the first layer is not accepted (" + code + ")");
            } else if (mode == "gap") {
                if (model.blocks.empty() && (kind == "retract" || kind == "deretract"))
                    model.initial_retract += -e;
                else
                    err("SLICE_UNKNOWN_MOTION", "motion outside any object block: " + code);
            } else if (mode == "approach") {
                if (kind == "extrude") {
                    model.blocks.push_back(pending);
                    cur = &model.blocks.back();
                    have_pending = false;
                    cur->deretract = approach_de;
                    cur->deretract_f = approach_de_f;
                    cur->fan_at_start = fan;
                    cur->accel_at_start = accel;
                    cur->start_x = x;
                    cur->start_y = y;
                    cur->items.push_back(Item{true, mv, {}});
                    if (std::abs(z - cur->z) > 1e-6)
                        err("SLICE_STRUCTURE", "first extrusion Z does not match the layer Z");
                    mode = "block";
                } else if (kind == "travel" || kind == "zmove") {
                } else if (kind == "deretract") {
                    approach_de += e;
                    approach_de_f = nf;
                } else if (kind == "retract") {
                    approach_de += e;
                } else {
                    err("SLICE_UNKNOWN_MOTION", "unexpected " + kind + " move while approaching object: " + code);
                }
            } else if (mode == "block") {
                if (cur && mv.z < cur->z - 1e-6)
                    err("SLICE_GEOMETRY", "move below layer Z");
                if (cur)
                    cur->items.push_back(Item{true, mv, {}});
            } else if (mode == "trailer") {
                if (kind == "wipe" || kind == "retract") {
                    if (cur)
                        cur->items.push_back(Item{true, mv, {}});
                } else {
                    end_trailer();
                    err("SLICE_UNKNOWN_MOTION", "motion after object stop marker that is not a retraction/wipe: " + code);
                }
            } else if (mode == "end") {
                err("SLICE_UNKNOWN_MOTION", "motion after end_print: " + code);
            }
            if (kind == "extrude") {
                if (std::abs(level) > kRetractTol)
                    err("SLICE_RETRACTION", "extrusion while filament is retracted");
                level = 0;
            } else if (kind == "wipe" || kind == "retract") {
                level += -e;
            } else if (kind == "deretract") {
                level -= e;
                if (std::abs(level) <= kRetractTol)
                    level = 0;
                if (level < -kRetractTol)
                    err("SLICE_RETRACTION", "deretraction exceeds previous retraction");
            }
            x = nx;
            y = ny;
            z = nz;
            f = nf;
            continue;
        }
        if (head == "G90")
            abs_xyz = true;
        else if (head == "G91") {
            abs_xyz = false;
            err("SLICE_UNSUPPORTED_GCODE", "relative positioning (G91) is not supported");
        } else if (head == "M83")
            rel_e = 1;
        else if (head == "M82") {
            rel_e = 0;
            err("SLICE_UNSUPPORTED_GCODE", "absolute extrusion (M82) is not supported");
        } else if (head == "G21" || head == "M73" || head == "SET_PRINT_STATS_INFO" || head == "TIMELAPSE_TAKE_PHOTO") {
        } else if (head == "G92") {
            auto w = words_of(code.substr(3));
            if (!(w.size() == 1 && w.count("E") && w["E"] == 0))
                err("SLICE_UNSUPPORTED_GCODE", "G92 with axes other than E0 is not supported: " + code);
        } else if (head == "G2" || head == "G3")
            err("SLICE_UNSUPPORTED_GCODE", "arc moves (" + head + ") are not supported");
        else if (head == "G10" || head == "G11")
            err("SLICE_UNSUPPORTED_GCODE", "firmware retraction is not supported");
        else if (head.size() > 1 && head[0] == 'T' && std::all_of(head.begin() + 1, head.end(), ::isdigit)) {
            if (head != "T0" || mode != "preamble" || tool_selected)
                err("SLICE_UNSUPPORTED_TOOL", "tool change " + head + " is not supported");
            tool_selected = true;
        } else if (head == "SET_VELOCITY_LIMIT") {
            accel = code;
            auto params_src = upper_copy(code);
            // ACCEL and ACCEL_TO_DECEL
            auto grab = [&](const std::string& key, double& dest, bool& has) {
                auto at = params_src.find(key + "=");
                if (at == std::string::npos)
                    return;
                dest = std::strtod(params_src.c_str() + at + key.size() + 1, nullptr);
                has = true;
            };
            grab("ACCEL_TO_DECEL", accel_d, has_d);
            grab("ACCEL", accel_a, has_a);
            if (mode == "block" && cur)
                cur->items.push_back(Item{false, {}, Cmd{i + 1, code, "accel"}});
        } else if (head == "SET_PRESSURE_ADVANCE") {
            auto up = upper_copy(code);
            auto at = up.find("ADVANCE=");
            if (at == std::string::npos || up.find("EXTRUDER=") != std::string::npos)
                err("SLICE_UNSUPPORTED_GCODE", "SET_PRESSURE_ADVANCE must only set ADVANCE: " + code);
            else {
                const double v = std::strtod(up.c_str() + at + 8, nullptr);
                if (have_pa && mode != "preamble" && std::abs(v - pa) > 1e-12)
                    err("SLICE_UNSUPPORTED_FEATURE", "pressure advance changes during the print");
                pa = v;
                have_pa = true;
            }
        } else if (head == "M106" || head == "M107") {
            auto w = words_of(code.substr(4));
            double val = 0;
            if (head == "M107")
                val = 0;
            else {
                if (w.count("P") && w["P"] != 0)
                    err("SLICE_UNSUPPORTED_GCODE", "auxiliary fan M106 is not supported");
                val = clampd(w.count("S") ? w["S"] : 255, 0, 255);
            }
            fan = val;
            Cmd cmd{i + 1, "FAN " + py_fixed(val, 4), "fan"};
            if (mode == "block" && cur)
                cur->items.push_back(Item{false, {}, cmd});
            else if (mode == "gap" || mode == "approach" || mode == "trailer") {
                int key = layer;
                if ((mode == "gap" || mode == "trailer") && !model.blocks.empty() && model.blocks.back().layer == layer)
                    key = layer + 1;
                model.gap_events[key].push_back(cmd);
            } else if (mode == "end")
                end_events.push_back(cmd);
            else
                preamble_events.push_back(cmd);
        } else if (head == "M140" || head == "M190") {
            auto w = words_of(code.substr(4));
            if (!w.count("S"))
                err("SLICE_UNSUPPORTED_GCODE", head + " without S");
            else if (!have_bed) {
                bed_temp = w["S"];
                have_bed = true;
            } else if (std::abs(w["S"] - bed_temp) > 1e-9)
                err("SLICE_UNSUPPORTED_FEATURE", "bed temperature changes during the print");
        } else if (head == "M104" || head == "M109") {
            auto w = words_of(code.substr(4));
            if (w.count("T") && w["T"] != 0)
                err("SLICE_UNSUPPORTED_TOOL", "temperature command for another tool");
            if (!w.count("S"))
                err("SLICE_UNSUPPORTED_GCODE", head + " without S");
            else if (!have_nozzle) {
                nozzle_temp = w["S"];
                have_nozzle = true;
            } else if (std::abs(w["S"] - nozzle_temp) > 1e-9)
                err("SLICE_UNSUPPORTED_FEATURE", "nozzle temperature changes during the print");
        } else if (head == "START_PRINT") {
            if (start_seen || mode != "preamble")
                err("SLICE_STRUCTURE", "start_print must appear once before the first layer");
            start_seen = true;
            std::string rest = code.substr(first_word(code).size());
            std::istringstream ws(rest);
            std::string tok;
            while (ws >> tok) {
                auto eq = tok.find('=');
                if (eq == std::string::npos)
                    continue;
                std::string k = upper_copy(tok.substr(0, eq));
                std::string v = tok.substr(eq + 1);
                if (v.size() >= 2 && ((v.front() == '\'' && v.back() == '\'') || (v.front() == '"' && v.back() == '"')))
                    v = v.substr(1, v.size() - 2);
                model.start_params[k] = v;
            }
        } else if (head == "END_PRINT") {
            if (end_seen)
                err("SLICE_STRUCTURE", "end_print appears twice");
            if (mode == "trailer")
                end_trailer();
            end_seen = true;
            mode = "end";
        } else {
            std::string lim;
            auto it = unsupported.find(head);
            if (it != unsupported.end())
                lim = it->second;
            else if (head.rfind("EXCLUDE_OBJECT", 0) == 0)
                lim = "object exclusion would cancel one copy's paths while the synchronized heads keep printing";
            else if (head.rfind("SET_PRESSURE_ADVANCE", 0) == 0)
                lim = "pressure advance must only set ADVANCE once for the single print extruder";
            else
                lim = "macro or command with unknown semantics; " + title + " cannot tell whether it moves the toolhead, extrudes or changes machine state, so it cannot be replicated safely on " + heads_word + " heads";
            err("SLICE_UNSUPPORTED_GCODE", "unsupported command " + head + ": " + lim);
        }
    }
    if (mode == "trailer")
        end_trailer();
    if (!start_seen)
        diags.error("SLICE_STRUCTURE", "no start_print call found; cannot read print temperatures");
    if (!end_seen)
        diags.error("SLICE_STRUCTURE", "no end_print found; the slice looks truncated");
    if (model.blocks.empty())
        diags.error("SLICE_EMPTY", "no printable layers found");
    if (!model.blocks.empty() && (int)model.blocks.size() != layer)
        diags.error("SLICE_STRUCTURE", "layer count does not match object blocks");
    if (obj_markers != (int)model.blocks.size())
        diags.error("SLICE_MULTI_OBJECT", "object markers do not match layers");
    if (start_seen) {
        const std::string extr = model.start_params.count("EXTRUDER") ? model.start_params["EXTRUDER"] : "0";
        if (extr != "0")
            diags.error("SLICE_UNSUPPORTED_TOOL", "slice does not start on T0");
        for (int t = 1; t <= 3; ++t) {
            const std::string key = "EXT" + std::to_string(t);
            std::string v = model.start_params.count(key) ? model.start_params[key] : "false";
            for (char& c : v)
                c = (char)std::tolower(static_cast<unsigned char>(c));
            if (v == "true")
                diags.error("SLICE_UNSUPPORTED_TOOL", "slice uses more than one extruder");
        }
        try {
            const std::string tkey = model.start_params.count("EXT0_TEMP") ? "EXT0_TEMP" : "EXTRUDER_TEMP";
            if (!model.start_params.count(tkey) || !model.start_params.count("BED_TEMP"))
                diags.error("SLICE_START_PARAMS", "start_print lacks EXTRUDER_TEMP/BED_TEMP");
            else {
                const double t0 = std::strtod(model.start_params[tkey].c_str(), nullptr);
                if (!have_nozzle)
                    nozzle_temp = t0;
                else if (std::abs(t0 - nozzle_temp) > 1e-9)
                    diags.error("SLICE_UNSUPPORTED_FEATURE", "first-layer and later nozzle temperatures differ");
                const double bt = std::strtod(model.start_params["BED_TEMP"].c_str(), nullptr);
                if (have_bed && std::abs(bt - bed_temp) > 1e-9)
                    diags.error("SLICE_UNSUPPORTED_FEATURE", "first-layer and later bed temperatures differ");
                bed_temp = bt;
                have_bed = true;
                have_nozzle = true;
            }
        } catch (...) {
            diags.error("SLICE_START_PARAMS", "start_print lacks EXTRUDER_TEMP/BED_TEMP");
        }
    }
    if (!have_pa)
        diags.warning("SLICE_NO_PA", "slice sets no pressure advance; printer defaults will apply");
    if (!diags.ok())
        return false;
    double lvl = model.initial_retract;
    for (Block& b : model.blocks) {
        if (std::abs(b.deretract - lvl) > kRetractTol)
            diags.error("SLICE_RETRACTION", "approach prime does not match the previous retraction");
        lvl = b.retract_at_end;
        auto mv = b.moves();
        if (!mv.empty()) {
            b.end_x = mv.back().x;
            b.end_y = mv.back().y;
        }
    }
    if (!diags.ok())
        return false;
    std::vector<std::pair<double, double>> ex_pts;
    double minx = 1e300, miny = 1e300, maxx = -1e300, maxy = -1e300;
    double ex0 = 1e300, ey0 = 1e300, ex1 = -1e300, ey1 = -1e300;
    for (const Block& b : model.blocks) {
        for (const Move& m : b.moves()) {
            minx = std::min(minx, std::min(m.x0, m.x));
            miny = std::min(miny, std::min(m.y0, m.y));
            maxx = std::max(maxx, std::max(m.x0, m.x));
            maxy = std::max(maxy, std::max(m.y0, m.y));
            if (m.kind == "extrude") {
                ex_pts.push_back({std::round(m.x0 * 1000) / 1000, std::round(m.y0 * 1000) / 1000});
                ex_pts.push_back({std::round(m.x * 1000) / 1000, std::round(m.y * 1000) / 1000});
                ex0 = std::min(ex0, std::min(m.x0, m.x));
                ey0 = std::min(ey0, std::min(m.y0, m.y));
                ex1 = std::max(ex1, std::max(m.x0, m.x));
                ey1 = std::max(ey1, std::max(m.y0, m.y));
                if (m.width <= 0)
                    diags.error("SLICE_WIDTH", "extrusion without ;WIDTH annotation");
            }
        }
    }
    if (!diags.ok())
        return false;
    model.nozzle_temp = nozzle_temp;
    model.bed_temp = bed_temp;
    model.pressure_advance = have_pa ? pa : 0;
    model.has_pa = have_pa;
    model.bbox_extrude[0] = ex0;
    model.bbox_extrude[1] = ey0;
    model.bbox_extrude[2] = ex1;
    model.bbox_extrude[3] = ey1;
    model.bbox_motion[0] = minx;
    model.bbox_motion[1] = miny;
    model.bbox_motion[2] = maxx;
    model.bbox_motion[3] = maxy;
    model.printable_area = cfg.count("printable_area") ? cfg["printable_area"] : "";
    model.raw_config = cfg;
    const char* keys[] = {"retraction_length", "retraction_speed", "retract_length_toolchange", "travel_speed",
                          "travel_acceleration", "initial_layer_travel_acceleration", "default_acceleration", "nozzle_diameter",
                          "filament_diameter", "layer_height", "initial_layer_print_height", "z_hop", "deretraction_speed",
                          "preheat_time", "wipe_distance"};
    const double fb[] = {0, 30, 0, 150, 0, 0, 0, 0.4, 1.75, 0.2, 0.2, 0, 0, 0, 0};
    for (int i = 0; i < 15; ++i)
        model.config[keys[i]] = cfg_first(cfg, keys[i], fb[i]);
    std::sort(ex_pts.begin(), ex_pts.end());
    ex_pts.erase(std::unique(ex_pts.begin(), ex_pts.end()), ex_pts.end());
    if (ex_pts.size() <= 2) {
        model.hull = ex_pts;
    } else {
        auto cross = [](const std::pair<double, double>& o, const std::pair<double, double>& a, const std::pair<double, double>& b) {
            return (a.first - o.first) * (b.second - o.second) - (a.second - o.second) * (b.first - o.first);
        };
        std::vector<std::pair<double, double>> lower, upper;
        for (const auto& p : ex_pts) {
            while (lower.size() >= 2 && cross(lower[lower.size() - 2], lower.back(), p) <= 0)
                lower.pop_back();
            lower.push_back(p);
        }
        for (auto it = ex_pts.rbegin(); it != ex_pts.rend(); ++it) {
            while (upper.size() >= 2 && cross(upper[upper.size() - 2], upper.back(), *it) <= 0)
                upper.pop_back();
            upper.push_back(*it);
        }
        if (!lower.empty())
            lower.pop_back();
        if (!upper.empty())
            upper.pop_back();
        model.hull = lower;
        model.hull.insert(model.hull.end(), upper.begin(), upper.end());
    }
    (void)preamble_events;
    return true;
}

double round_n(double v, int n)
{
    const double p = std::pow(10.0, n);
    return std::nearbyint(v * p) / p;
}

using Pt = std::pair<double, double>;

double seg_point_dist(Pt p, Pt a, Pt b)
{
    const double dx = b.first - a.first, dy = b.second - a.second;
    const double L2 = dx * dx + dy * dy;
    if (L2 == 0)
        return std::hypot(p.first - a.first, p.second - a.second);
    const double t = clampd(((p.first - a.first) * dx + (p.second - a.second) * dy) / L2, 0, 1);
    return std::hypot(p.first - (a.first + t * dx), p.second - (a.second + t * dy));
}

int orient(Pt p, Pt q, Pt r)
{
    const double v = (q.first - p.first) * (r.second - p.second) - (q.second - p.second) * (r.first - p.first);
    return (v > 1e-12) - (v < -1e-12);
}

bool segs_intersect(Pt a, Pt b, Pt c, Pt d)
{
    const int o1 = orient(a, b, c), o2 = orient(a, b, d), o3 = orient(c, d, a), o4 = orient(c, d, b);
    return o1 != o2 && o3 != o4 && o1 != 0 && o3 != 0;
}

bool point_in_convex(Pt p, const std::vector<Pt>& poly)
{
    if (poly.size() < 3)
        return false;
    int sign = 0;
    for (size_t i = 0; i < poly.size(); ++i) {
        const Pt a = poly[i], b = poly[(i + 1) % poly.size()];
        const double c = (b.first - a.first) * (p.second - a.second) - (b.second - a.second) * (p.first - a.first);
        const int s = (c > 0) - (c < 0);
        if (s == 0)
            continue;
        if (sign == 0)
            sign = s;
        else if (s != sign)
            return false;
    }
    return true;
}

double poly_distance(const std::vector<Pt>& P, const std::vector<Pt>& Q)
{
    if (P.empty() || Q.empty())
        return 0;
    if (point_in_convex(P[0], Q) || point_in_convex(Q[0], P))
        return 0;
    double best = 1e300;
    for (size_t i = 0; i < P.size(); ++i) {
        const Pt a = P[i], b = P[(i + 1) % P.size()];
        for (size_t j = 0; j < Q.size(); ++j) {
            const Pt c = Q[j], d = Q[(j + 1) % Q.size()];
            if (segs_intersect(a, b, c, d))
                return 0;
            best = std::min(best, std::min(seg_point_dist(a, c, d), seg_point_dist(b, c, d)));
            best = std::min(best, std::min(seg_point_dist(c, a, b), seg_point_dist(d, a, b)));
        }
    }
    return best;
}

double bbox_gap(const double* a, const double* b)
{
    const double dx = std::max(0.0, std::max(a[0], b[0]) - std::min(a[2], b[2]));
    const double dy = std::max(0.0, std::max(a[1], b[1]) - std::min(a[3], b[3]));
    return std::hypot(dx, dy);
}

void bed_bounds(const SliceModel& model, double& bx0, double& by0, double& bx1, double& by1)
{
    std::vector<double> bed;
    if (!model.printable_area.empty()) {
        std::string text = model.printable_area;
        for (char& c : text)
            if (c == ',' || c == 'x' || c == 'X')
                c = ' ';
        std::istringstream in(text);
        double v = 0;
        while (in >> v)
            bed.push_back(v);
    }
    if (bed.size() < 8)
        bed = {0, 0, 300, 0, 300, 300, 0, 300};
    bx0 = by0 = 1e300;
    bx1 = by1 = -1e300;
    for (size_t i = 0; i + 1 < bed.size(); i += 2) {
        bx0 = std::min(bx0, bed[i]);
        bx1 = std::max(bx1, bed[i]);
        by0 = std::min(by0, bed[i + 1]);
        by1 = std::max(by1, bed[i + 1]);
    }
}

double purge_band_top(const SliceModel& model, const PlanOpt& o)
{
    const double h = model.blocks[0].z;
    const double w = o.purge_e_per_mm * kPi * std::pow(model.config.at("filament_diameter") / 2.0, 2) / h;
    const double laneA = w / 2.0 + 0.1;
    const double laneB = laneA + w + o.purge_lane_gap;
    return laneB + w / 2.0;
}

bool auto_layout(const SliceModel& model, const QuadroMachineProfile& prof, const PlanOpt& o, int k,
                 int& cols, double& sync, double& cp, double& rp, double& cx, double& cy)
{
    double bx0, by0, bx1, by1;
    bed_bounds(model, bx0, by0, bx1, by1);
    const double ux0 = std::max(bx0, prof.mesh.min_x);
    const double ux1 = std::min(bx1, prof.mesh.max_x);
    const double uy0 = std::max(by0, std::max(prof.mesh.min_y, purge_band_top(model, o) + 1.0));
    const double uy1 = std::min(by1, prof.mesh.max_y);
    const double W = std::max(model.bbox_extrude[2] - model.bbox_extrude[0], model.bbox_motion[2] - model.bbox_motion[0]);
    const double H = std::max(model.bbox_extrude[3] - model.bbox_extrude[1], model.bbox_motion[3] - model.bbox_motion[1]);
    const int nh = (int)o.heads.size();
    std::vector<double> oxs, oys;
    for (int t : o.heads) {
        oxs.push_back(prof.offsets[t].x);
        oys.push_back(prof.offsets[t].y);
    }
    double ox_delta = 0;
    for (int i = 0; i + 1 < nh; ++i)
        ox_delta = std::max(ox_delta, oxs[i] - oxs[i + 1]);
    const double need_sync = prof.min_clearance + o.head_margin + ox_delta;
    const double dy = *std::max_element(oys.begin(), oys.end()) - *std::min_element(oys.begin(), oys.end());
    double g = 5.0;
    while (g >= o.min_gap - 1e-9) {
        for (int c = 1; c <= k; ++c) {
            const int rows = (int)std::ceil(k / (double)c);
            cp = W + g;
            rp = H + g;
            sync = std::max(need_sync, (c - 1) * cp + W + g);
            const double span_x = (nh - 1) * sync + (c - 1) * cp + W;
            const double span_y = (rows - 1) * rp + H + dy;
            if (span_x <= (ux1 - ux0) - 1e-9 && span_y <= (uy1 - uy0) - 1e-9) {
                cols = c;
                cx = 0.5 * (ux0 + ux1);
                cy = 0.5 * (uy0 + uy1) + 0.5 * (*std::max_element(oys.begin(), oys.end()) + *std::min_element(oys.begin(), oys.end()));
                return true;
            }
        }
        g -= 0.25;
    }
    return false;
}

void stacks_of(const QuadroMachineProfile& prof, double margin, std::array<double, 4>& home, std::array<double, 4>& left, std::array<double, 4>& right)
{
    const double c = prof.min_clearance;
    for (int t = 0; t < 4; ++t)
        home[t] = prof.carriages[t].position_endstop;
    for (int t = 0; t < 4; ++t) {
        if (t == 0) {
            left[t] = prof.carriages[t].position_min;
            continue;
        }
        double v = std::max(prof.carriages[t].position_min, left[t - 1] + c);
        if (std::abs(v - home[t]) > 1e-9)
            v = std::max(prof.carriages[t].position_min, left[t - 1] + c + margin);
        left[t] = v;
    }
    for (int t = 3; t >= 0; --t) {
        if (t == 3) {
            right[t] = prof.carriages[t].position_max;
            continue;
        }
        double v = std::min(prof.carriages[t].position_max, right[t + 1] - c);
        if (std::abs(v - home[t]) > 1e-9)
            v = std::min(prof.carriages[t].position_max, right[t + 1] - c - margin);
        right[t] = v;
    }
}

bool apply_mirror_layout(const SliceModel& model, const QuadroMachineProfile& prof, FarmPlan& plan, Diags& diags)
{
    if (!plan.o.mirror)
        return true;
    const std::string title = quadro_mode_title(QuadroProductionMode::Mirror);
    if (plan.slots.size() != 1) {
        diags.error("PLAN_MIRROR_LIMITS", title + " needs one placed copy");
        return false;
    }
    const double ox0 = plan.offsets[0][0];
    const double ox1 = plan.offsets[1][0];
    const double need = prof.min_clearance + plan.o.head_margin;
    double xmin = model.bbox_motion[0] + plan.slots[0].dx;
    double xmax = model.bbox_motion[2] + plan.slots[0].dx;
    double bx0, by0, bx1, by1;
    bed_bounds(model, bx0, by0, bx1, by1);
    const double ux0 = std::max(bx0, prof.mesh.min_x);
    const double ux1 = std::min(bx1, prof.mesh.max_x);
    const double width = xmax - xmin;
    const double span = 2.0 * width + need + ox0 - ox1;
    if (span > (ux1 - ux0) + 1e-9) {
        diags.error("PLAN_DOES_NOT_FIT", title + " copies do not fit the measured bed area");
        return false;
    }
    const double placed_xmin = 0.5 * (ux0 + ux1) - 0.5 * span;
    const double shift = placed_xmin - xmin;
    plan.slots[0].dx = round_n(plan.slots[0].dx + shift, 6);
    plan.slots[0].cx = round_n(plan.slots[0].cx + shift, 6);
    xmin = model.bbox_motion[0] + plan.slots[0].dx;
    xmax = model.bbox_motion[2] + plan.slots[0].dx;
    // Smallest M that keeps T0 and T1 at least min_clearance + head_margin apart
    // when T0 is at xmax: (2M - xmax + ox1) - (xmax + ox0) >= need.
    plan.mirror_axis = xmax + 0.5 * (need + ox0 - ox1);
    return true;
}

bool layout_slots(const SliceModel& model, const QuadroMachineProfile& prof, int count, FarmPlan& plan, Diags& diags,
                  const PlanOpt* opt = nullptr)
{
    PlanOpt o = opt ? *opt : PlanOpt{};
    o.count = count;
    const int nh = (int)o.heads.size();
    if (nh <= 0 || count < nh || count % nh) {
        diags.error("PLAN_COUNT", "requested count " + std::to_string(count) + " is not a positive multiple of " + std::to_string(nh > 0 ? nh : 4));
        return false;
    }
    const double fx0 = model.bbox_extrude[0], fy0 = model.bbox_extrude[1], fx1 = model.bbox_extrude[2], fy1 = model.bbox_extrude[3];
    const double fcx = 0.5 * (fx0 + fx1), fcy = 0.5 * (fy0 + fy1);
    const int k = count / nh;
    int cols = 0;
    double sync = 0, cp = 0, rp = 0, cxb = 0, cyb = 0;
    if (!auto_layout(model, prof, o, k, cols, sync, cp, rp, cxb, cyb)) {
        diags.error("PLAN_DOES_NOT_FIT", "copies do not fit the measured bed area");
        return false;
    }
    cols = std::min(cols, k);
    const int rows = (int)std::ceil(k / (double)cols);
    const double span_x = (nh - 1) * sync + (cols - 1) * cp;
    const double x0 = cxb - span_x / 2.0;
    const double y0 = cyb - (rows - 1) * rp / 2.0;
    plan = FarmPlan{};
    plan.o = o;
    plan.sync_pitch = sync;
    plan.mesh = &prof.mesh;
    plan.profile = &prof;
    for (int t = 0; t < 4; ++t)
        plan.offsets[t] = {prof.offsets[t].x, prof.offsets[t].y, prof.offsets[t].z};
    int index = 0;
    for (int r = 0; r < rows; ++r) {
        if (r % 2 == 0) {
            for (int c = 0; c < cols && index < k; ++c, ++index) {
                const double cx = x0 + c * cp, cy = y0 + r * rp;
                plan.slots.push_back(ESlot{index, c, r, round_n(cx, 6), round_n(cy, 6), round_n(cx - fcx, 6), round_n(cy - fcy, 6)});
            }
        } else {
            for (int c = cols - 1; c >= 0 && index < k; --c, ++index) {
                const double cx = x0 + c * cp, cy = y0 + r * rp;
                plan.slots.push_back(ESlot{index, c, r, round_n(cx, 6), round_n(cy, 6), round_n(cx - fcx, 6), round_n(cy - fcy, 6)});
            }
        }
    }
    return apply_mirror_layout(model, prof, plan, diags);
}

// Bed height under the XY that cmd_xy prints for head t.
double sample_cmd_z(const FarmPlan& plan, int t, const ESlot& slot, double x, double y)
{
    const auto cmd = plan.cmd_xy(t, slot, x - slot.dx, y - slot.dy, false);
    const auto& o = plan.offsets[t];
    return plan.mesh->z(cmd.first, cmd.second - o[1]) + o[2];
}

// Farm samples S(). Copy and Mirror pass printed_xy to sample the cmd_xy position.
double sample_head_delta(const FarmPlan& plan, const double bbox[4], bool printed_xy = false)
{
    double worst = 0;
    const double step = 2.0;
    for (const ESlot& slot : plan.slots) {
        const double x0 = bbox[0] + slot.dx, x1 = bbox[2] + slot.dx;
        const double y0 = bbox[1] + slot.dy, y1 = bbox[3] + slot.dy;
        const int nx = std::max(1, (int)std::ceil((x1 - x0) / step - 1e-12));
        const int ny = std::max(1, (int)std::ceil((y1 - y0) / step - 1e-12));
        for (int ix = 0; ix <= nx; ++ix) {
            const double x = x0 + (x1 - x0) * ix / nx;
            for (int iy = 0; iy <= ny; ++iy) {
                const double y = y0 + (y1 - y0) * iy / ny;
                double lo = 1e300, hi = -1e300;
                for (int t : plan.o.heads) {
                    const double v = printed_xy ? sample_cmd_z(plan, t, slot, x, y) : plan.S(t, x, y);
                    lo = std::min(lo, v);
                    hi = std::max(hi, v);
                }
                worst = std::max(worst, hi - lo);
            }
        }
    }
    return worst;
}

bool make_plan(const SliceModel& model, const QuadroMachineProfile& prof, int count, int foundation_layers, FarmPlan& plan, Diags& diags,
               const PlanOpt* opt = nullptr)
{
    PlanOpt o = opt ? *opt : PlanOpt{};
    o.count = count;
    o.foundation_layers = foundation_layers;
    const int n = o.count;
    const int nh = (int)o.heads.size();
    if (nh <= 0 || n < nh || n % nh) {
        diags.error("PLAN_COUNT", "requested count " + std::to_string(n) + " is not a positive multiple of " + std::to_string(nh > 0 ? nh : 4));
        return false;
    }
    const int F = o.foundation_layers;
    if (!(1 <= F && F < model.layer_count())) {
        diags.error("PLAN_FOUNDATION", "foundation_layers=" + std::to_string(F) + " must be between 1 and " + std::to_string(model.layer_count() - 1));
        return false;
    }
    const double nozzle = prof.extruders[0].nozzle_diameter;
    for (int t = 0; t < 4; ++t) {
        if (std::abs(prof.extruders[t].nozzle_diameter - model.config.at("nozzle_diameter")) > 1e-6)
            diags.error("PLAN_NOZZLE", "nozzle differs from the slice");
        if (std::abs(prof.extruders[t].filament_diameter - model.config.at("filament_diameter")) > 1e-6)
            diags.error("PLAN_FILAMENT", "filament diameter differs from the slice");
        if (model.nozzle_temp > prof.extruders[t].max_temp || model.nozzle_temp < prof.extruders[t].min_extrude_temp)
            diags.error("PLAN_TEMP", "nozzle temperature outside limits");
    }
    if (model.bed_temp > prof.bed_max_temp)
        diags.error("PLAN_TEMP", "bed temperature above limit");
    if (std::abs(prof.mesh.z(150.0, 150.0)) > 0.005)
        diags.warning("PLAN_MESH_DATUM", "mesh is not zero at the Z-home point");
    if (!diags.ok())
        return false;

    const double fx0 = model.bbox_extrude[0], fy0 = model.bbox_extrude[1], fx1 = model.bbox_extrude[2], fy1 = model.bbox_extrude[3];
    const double fcx = 0.5 * (fx0 + fx1), fcy = 0.5 * (fy0 + fy1);
    const double mx0 = model.bbox_motion[0], my0 = model.bbox_motion[1], mx1 = model.bbox_motion[2], my1 = model.bbox_motion[3];
    const int k = n / nh;
    double bx0, by0, bx1, by1;
    bed_bounds(model, bx0, by0, bx1, by1);
    int cols = 0;
    double sync = 0, cp = 0, rp = 0, cxb = 0, cyb = 0;
    if (!auto_layout(model, prof, o, k, cols, sync, cp, rp, cxb, cyb)) {
        diags.error("PLAN_DOES_NOT_FIT", "copies do not fit the measured bed area");
        return false;
    }
    cols = std::min(cols, k);
    const int rows = (int)std::ceil(k / (double)cols);
    const double span_x = (nh - 1) * sync + (cols - 1) * cp;
    const double x0 = cxb - span_x / 2.0;
    const double y0 = cyb - (rows - 1) * rp / 2.0;
    plan = FarmPlan{};
    plan.o = o;
    plan.sync_pitch = sync;
    plan.foundation_layers = F;
    plan.mesh = &prof.mesh;
    plan.profile = &prof;
    for (int t = 0; t < 4; ++t)
        plan.offsets[t] = {prof.offsets[t].x, prof.offsets[t].y, prof.offsets[t].z};
    for (const Block& b : model.blocks)
        plan.layer_z.push_back(b.z);
    stacks_of(prof, o.park_margin, plan.park_home, plan.left_stack, plan.right_stack);

    int index = 0;
    for (int r = 0; r < rows; ++r) {
        if (r % 2 == 0) {
            for (int c = 0; c < cols && index < k; ++c, ++index) {
                const double cx = x0 + c * cp, cy = y0 + r * rp;
                plan.slots.push_back(ESlot{index, c, r, round_n(cx, 6), round_n(cy, 6), round_n(cx - fcx, 6), round_n(cy - fcy, 6)});
            }
        } else {
            for (int c = cols - 1; c >= 0 && index < k; --c, ++index) {
                const double cx = x0 + c * cp, cy = y0 + r * rp;
                plan.slots.push_back(ESlot{index, c, r, round_n(cx, 6), round_n(cy, 6), round_n(cx - fcx, 6), round_n(cy - fcy, 6)});
            }
        }
    }
    if (!apply_mirror_layout(model, prof, plan, diags))
        return false;

    struct CopyBox { std::vector<Pt> hull; double bbox[4]; double motion[4]; int t; int slot; };
    std::vector<CopyBox> copies;
    for (int t : o.heads) {
        for (const ESlot& s : plan.slots) {
            const double dyp = s.dy - plan.offsets[t][1];
            CopyBox box;
            box.t = t;
            box.slot = s.index;
            if (o.mirror && t == 1) {
                for (const Pt& p : model.hull)
                    box.hull.push_back({2.0 * plan.mirror_axis - (p.first + s.dx), p.second + dyp});
                box.bbox[0] = 2.0 * plan.mirror_axis - (fx1 + s.dx); box.bbox[1] = fy0 + dyp;
                box.bbox[2] = 2.0 * plan.mirror_axis - (fx0 + s.dx); box.bbox[3] = fy1 + dyp;
                box.motion[0] = 2.0 * plan.mirror_axis - (mx1 + s.dx); box.motion[1] = my0 + dyp;
                box.motion[2] = 2.0 * plan.mirror_axis - (mx0 + s.dx); box.motion[3] = my1 + dyp;
            } else {
                const double dxp = s.dx + sync * t;
                for (const Pt& p : model.hull)
                    box.hull.push_back({p.first + dxp, p.second + dyp});
                box.bbox[0] = fx0 + dxp; box.bbox[1] = fy0 + dyp; box.bbox[2] = fx1 + dxp; box.bbox[3] = fy1 + dyp;
                box.motion[0] = mx0 + dxp; box.motion[1] = my0 + dyp; box.motion[2] = mx1 + dxp; box.motion[3] = my1 + dyp;
            }
            copies.push_back(std::move(box));
        }
    }
    auto check = [&](const std::string& name, bool ok, const std::string& detail) {
        if (!ok)
            diags.error("PLAN_" + name, detail);
    };
    double worst_in = 1e300;
    for (const CopyBox& v : copies)
        worst_in = std::min(worst_in, std::min(std::min(v.motion[0] - bx0, v.motion[1] - by0), std::min(bx1 - v.motion[2], by1 - v.motion[3])));
    check("BED_BOUNDS", worst_in >= 0, "a copy leaves the printable area");
    double worst_mesh = 1e300;
    for (const CopyBox& v : copies)
        worst_mesh = std::min(worst_mesh, std::min(std::min(v.bbox[0] - prof.mesh.min_x, v.bbox[1] - prof.mesh.min_y),
                                                   std::min(prof.mesh.max_x - v.bbox[2], prof.mesh.max_y - v.bbox[3])));
    check("MESH_COVERAGE", worst_mesh >= 0, "a deposited footprint leaves the measured mesh");
    double min_gap = 1e300;
    for (size_t i = 0; i < copies.size(); ++i) {
        for (size_t j = i + 1; j < copies.size(); ++j) {
            if (bbox_gap(copies[i].bbox, copies[j].bbox) > 60.0)
                continue;
            min_gap = std::min(min_gap, poly_distance(copies[i].hull, copies[j].hull));
        }
    }
    if (min_gap == 1e300)
        min_gap = 1e9;
    check("COPY_GAP", min_gap >= o.min_gap, "copies are closer than the minimum gap");
    double min_env = 1e300;
    for (size_t i = 0; i < copies.size(); ++i)
        for (size_t j = 0; j < copies.size(); ++j)
            if (i != j)
                min_env = std::min(min_env, bbox_gap(copies[i].motion, copies[j].bbox));
    check("MOTION_ENVELOPE", min_env >= o.min_gap / 2.0 || min_env >= 1e8, "nozzle motion enters another copy");

    const double w_purge = o.purge_e_per_mm * kPi * std::pow(model.config.at("filament_diameter") / 2.0, 2) / plan.layer_z[0];
    double parts_min_y = 1e300;
    for (const CopyBox& v : copies)
        parts_min_y = std::min(parts_min_y, v.bbox[1]);
    const double laneA = by0 + w_purge / 2.0 + 0.1;
    const double laneB = laneA + w_purge + o.purge_lane_gap;
    const double gap_to_parts = parts_min_y - (laneB + w_purge / 2.0);
    const double lx0 = bx0 + o.purge_edge_margin;
    const double rx0 = bx1 - o.purge_edge_margin - o.purge_length;
    check("PURGE_LANES", gap_to_parts >= 1.0 && rx0 - (lx0 + o.purge_length) >= 5.0, "prime lines do not fit in front of the copies");
    plan.purge[0] = {lx0, lx0 + o.purge_length, laneA};
    plan.purge[1] = {rx0, rx0 + o.purge_length, laneA};
    plan.purge[2] = {lx0, lx0 + o.purge_length, laneB};
    plan.purge[3] = {rx0, rx0 + o.purge_length, laneB};

    const double c = prof.min_clearance;
    for (int t : o.heads)
        plan.copy_delta[t] = sync * t + plan.offsets[t][0];
    if (o.mirror) {
        const ESlot& slot = plan.slots.front();
        const double xmin = mx0 + slot.dx;
        const double xmax = mx1 + slot.dx;
        const double ox0 = plan.offsets[0][0];
        const double ox1 = plan.offsets[1][0];
        const double M = plan.mirror_axis;
        const double need = c + o.head_margin;
        const double closest = (2.0 * M - xmax + ox1) - (xmax + ox0);
        const std::string title = quadro_mode_title(QuadroProductionMode::Mirror);
        check("MIRROR_CLEARANCE", closest + 1e-9 >= need, title + " heads would be closer than min_clearance + head_margin");
        const double t0_lo = xmin + ox0;
        const double t0_hi = xmax + ox0;
        const double t1_lo = 2.0 * M - xmax + ox1;
        const double t1_hi = 2.0 * M - xmin + ox1;
        const bool limits_ok =
            t0_lo >= prof.carriages[0].position_min - 1e-6 && t0_hi <= prof.carriages[0].position_max + 1e-6 &&
            t1_lo >= prof.carriages[1].position_min - 1e-6 && t1_hi <= prof.carriages[1].position_max + 1e-6;
        check("MIRROR_LIMITS", limits_ok, title + " carriage range is outside the limits");
        for (int t : o.heads) {
            std::vector<double> xs;
            if (t == 1) {
                xs.push_back(2.0 * M - (mx1 + slot.dx) + plan.offsets[t][0]);
                xs.push_back(2.0 * M - (mx0 + slot.dx) + plan.offsets[t][0]);
            } else {
                xs.push_back(mx0 + slot.dx + plan.offsets[t][0]);
                xs.push_back(mx1 + slot.dx + plan.offsets[t][0]);
            }
            xs.push_back(plan.purge[t].x0 + plan.offsets[t][0]);
            xs.push_back(plan.purge[t].x1 + plan.offsets[t][0]);
            const double lo = *std::min_element(xs.begin(), xs.end());
            const double hi = *std::max_element(xs.begin(), xs.end());
            check("TOOL_REACH_T" + std::to_string(t),
                  prof.carriages[t].position_min - 1e-6 <= lo && hi <= prof.carriages[t].position_max + 1e-6,
                  "a head cannot reach its copies");
        }
    } else {
        for (int t : o.heads) {
            std::vector<double> xs;
            for (const ESlot& s : plan.slots) {
                xs.push_back(mx0 + s.dx + sync * t + plan.offsets[t][0]);
                xs.push_back(mx1 + s.dx + sync * t + plan.offsets[t][0]);
            }
            xs.push_back(plan.purge[t].x0 + plan.offsets[t][0]);
            xs.push_back(plan.purge[t].x1 + plan.offsets[t][0]);
            const double lo = *std::min_element(xs.begin(), xs.end());
            const double hi = *std::max_element(xs.begin(), xs.end());
            const double allow_lo = std::max(prof.carriages[t].position_min, t > 0 ? plan.left_stack[t - 1] + c : -1e9);
            const double allow_hi = std::min(prof.carriages[t].position_max, t < 3 ? plan.right_stack[t + 1] - c : 1e9);
            check("TOOL_REACH_T" + std::to_string(t), allow_lo - 1e-6 <= lo && hi <= allow_hi + 1e-6, "a head cannot reach its copies");
        }
        std::vector<double> cxs;
        for (const ESlot& s : plan.slots) {
            cxs.push_back(mx0 + s.dx);
            cxs.push_back(mx1 + s.dx);
        }
        const double clo = *std::min_element(cxs.begin(), cxs.end());
        const double chi = *std::max_element(cxs.begin(), cxs.end());
        bool copy_ok = true;
        for (int t : o.heads) {
            if (clo + plan.copy_delta[t] < prof.carriages[t].position_min - 1e-6 || chi + plan.copy_delta[t] > prof.carriages[t].position_max + 1e-6)
                copy_ok = false;
        }
        check("COPY_LIMITS", copy_ok, "COPY carriage range is outside the limits");
        double spacing = 1e300;
        for (int i = 0; i + 1 < nh; ++i)
            spacing = std::min(spacing, plan.copy_delta[o.heads[i + 1]] - plan.copy_delta[o.heads[i]]);
        check("COPY_CLEARANCE", spacing >= c - 1e-9, "COPY carriage spacing is below min_clearance");
        std::vector<int> unused;
        for (int t = 0; t < 4; ++t) {
            if (std::find(o.heads.begin(), o.heads.end(), t) == o.heads.end())
                unused.push_back(t);
        }
        if (!unused.empty() && !o.heads.empty()) {
            const int last = o.heads.back();
            const int nxt = unused.front();
            const double margin = plan.park_home[nxt] - (chi + plan.copy_delta[last]);
            check("PARKED_HEADS_CLEAR", margin >= c - 1e-9, "COPY phase leaves a parked neighbour inside min_clearance");
        }
    }
    std::vector<double> ys;
    for (const ESlot& s : plan.slots) {
        ys.push_back(my0 + s.dy);
        ys.push_back(my1 + s.dy);
    }
    for (int t : o.heads)
        ys.push_back(plan.purge[t].y + plan.offsets[t][1]);
    check("Y_LIMITS", prof.carriage_y.position_min <= *std::min_element(ys.begin(), ys.end()) &&
                          *std::max_element(ys.begin(), ys.end()) <= prof.carriage_y.position_max,
          "Y range is outside the carriage limits");

    const double hmin = o.h_min_ratio * nozzle, hmax = o.h_max_ratio * nozzle;
    double glo = 1e9, ghi = -1e9;
    for (int t : o.heads) {
        for (const ESlot& s : plan.slots) {
            for (int L = 2; L <= F; ++L) {
                for (const Move& m : model.blocks[L - 1].moves()) {
                    if (m.kind != "extrude")
                        continue;
                    const double h = plan.thickness(L, t, m.x + s.dx, m.y + s.dy);
                    glo = std::min(glo, h);
                    ghi = std::max(ghi, h);
                }
            }
        }
    }
    if (F > 1)
        check("FOUNDATION_THICKNESS", hmin <= glo && ghi <= hmax, "foundation thickness is outside the nozzle limits");
    return diags.ok();
}

std::string sha256_hex(const std::string& data)
{
    // Compact SHA-256. Output is lowercase hex.
    static const uint32_t K[64] = {
        0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
        0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
        0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
        0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
        0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
        0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
        0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
        0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2};
    auto rotr = [](uint32_t x, uint32_t n) { return (x >> n) | (x << (32 - n)); };
    uint32_t h[8] = {0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19};
    std::string msg = data;
    const uint64_t bits = (uint64_t)data.size() * 8;
    msg.push_back((char)0x80);
    while (msg.size() % 64 != 56)
        msg.push_back(0);
    for (int i = 7; i >= 0; --i)
        msg.push_back((char)((bits >> (i * 8)) & 0xff));
    for (size_t off = 0; off < msg.size(); off += 64) {
        uint32_t w[64];
        for (int i = 0; i < 16; ++i)
            w[i] = ((uint32_t)(unsigned char)msg[off + i * 4] << 24) | ((uint32_t)(unsigned char)msg[off + i * 4 + 1] << 16) |
                   ((uint32_t)(unsigned char)msg[off + i * 4 + 2] << 8) | (uint32_t)(unsigned char)msg[off + i * 4 + 3];
        for (int i = 16; i < 64; ++i) {
            const uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            const uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
        for (int i = 0; i < 64; ++i) {
            const uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
            const uint32_t ch = (e & f) ^ ((~e) & g);
            const uint32_t t1 = hh + S1 + ch + K[i] + w[i];
            const uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
            const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            const uint32_t t2 = S0 + maj;
            hh = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    }
    std::ostringstream out;
    for (uint32_t v : h) {
        char buf[9];
        std::snprintf(buf, sizeof(buf), "%08x", v);
        out << buf;
    }
    return out.str();
}

std::string py_repr(double v)
{
    std::ostringstream out;
    out << v;
    std::string s = out.str();
    if (s.find('.') == std::string::npos && s.find('e') == std::string::npos && s.find('E') == std::string::npos)
        s += ".0";
    return s;
}

struct FarmGenerator
{
    const SliceModel& m;
    const QuadroMachineProfile& p;
    const FarmPlan& plan;
    std::vector<std::string> lines;
    std::vector<double> times;
    std::map<std::string, int> marks;
    std::array<double, 4> carriage{{-1e300, -1e300, -1e300, -1e300}};
    bool have_carriage = false;
    double now = 0;
    std::array<double, 4> level{};
    std::array<double, 4> fan{{-1, -1, -1, -1}};
    bool have_z = false;
    double z = 0;
    double top_phys = 0;
    double pos[3] = {0, 0, 0};
    bool have_pos[3] = {false, false, false};
    double feed = 3000;
    double retract_len = 0, retract_f = 0, toolchange_retract = 0;
    double travel_f = 0, travel_acc = 0, first_travel_acc = 0, lift_f = 0, descend_f = 0;
    std::vector<double> zs;
    std::string input_sha, profile_fp;

    FarmGenerator(const SliceModel& model, const QuadroMachineProfile& prof, const FarmPlan& pl, std::string sha, std::string fp)
        : m(model), p(prof), plan(pl), input_sha(std::move(sha)), profile_fp(std::move(fp))
    {
        retract_len = m.config.at("retraction_length");
        retract_f = m.config.at("retraction_speed") * 60.0;
        toolchange_retract = std::max(m.config.at("retract_length_toolchange"), retract_len);
        travel_f = std::min(m.config.at("travel_speed"), p.max_velocity) * 60.0;
        const double travel_acc_cfg = m.config.at("travel_acceleration") != 0 ? m.config.at("travel_acceleration") : m.config.at("default_acceleration");
        travel_acc = std::min(travel_acc_cfg, p.max_accel);
        const double first_cfg = m.config.at("initial_layer_travel_acceleration") != 0 ? m.config.at("initial_layer_travel_acceleration") : travel_acc;
        first_travel_acc = std::min(first_cfg, p.max_accel);
        const double zmax_f = p.max_z_velocity * 60.0;
        lift_f = std::min(plan.o.lift_feed, zmax_f);
        descend_f = std::min(plan.o.descend_feed, zmax_f);
    }

    void out(const std::string& s, double dt = 0)
    {
        now += dt;
        lines.push_back(s);
        times.push_back(now);
    }

    void mark(const std::string& name) { marks[name] = (int)lines.size(); }

    void insert_line(int idx, const std::string& text)
    {
        lines.insert(lines.begin() + idx, text);
        times.insert(times.begin() + idx, idx > 0 ? times[idx - 1] : 0.0);
        for (auto& kv : marks) {
            if (kv.second >= idx)
                ++kv.second;
        }
    }

    void schedule_preheat(int head, double temp, double preheat_time, const std::string& since_mark)
    {
        const int lo = marks.count(since_mark) ? marks[since_mark] : 0;
        int idx = (int)times.size();
        while (idx - 1 > lo && now - times[idx - 1] < preheat_time)
            --idx;
        const double lead = now - (idx > 0 ? times[idx - 1] : 0.0);
        insert_line(idx, "M104 T" + std::to_string(head) + " S" + py_fixed(temp, 0) + " ; preheat " + py_fixed(lead, 0) +
                             " s ahead (preheat_time " + py_fixed(preheat_time, 0) + " s)");
    }

    void g1(const double* x, const double* y, const double* zz, const double* e, const double* f)
    {
        std::string parts = "G1";
        if (x) parts += " X" + py_fixed(*x, 4);
        if (y) parts += " Y" + py_fixed(*y, 4);
        if (zz) {
            parts += " Z" + py_fixed(*zz, 5);
            z = *zz;
            have_z = true;
        }
        if (e) parts += " E" + py_fixed(*e, 6);
        if (f) {
            parts += " F" + py_feed(*f);
            feed = *f;
        }
        double npos[3] = {x ? *x : pos[0], y ? *y : pos[1], zz ? *zz : pos[2]};
        double dt = 0;
        if (have_pos[0] && have_pos[1] && have_pos[2] && (x || y || zz || e)) {
            const bool known = (!x || have_pos[0]) && (!y || have_pos[1]) && (!zz || have_pos[2]);
            if (known && have_pos[0] && have_pos[1] && have_pos[2]) {
                double dist = std::sqrt((npos[0] - pos[0]) * (npos[0] - pos[0]) + (npos[1] - pos[1]) * (npos[1] - pos[1]) +
                                        (npos[2] - pos[2]) * (npos[2] - pos[2]));
                if (dist == 0 && e)
                    dist = std::abs(*e);
                double v = std::min(feed / 60.0, p.max_velocity);
                if (zz && !x && !y)
                    v = std::min(v, p.max_z_velocity);
                dt = v > 0 ? dist / v : 0.0;
            }
        }
        pos[0] = npos[0]; pos[1] = npos[1]; pos[2] = npos[2];
        if (x) have_pos[0] = true;
        if (y) have_pos[1] = true;
        if (zz) have_pos[2] = true;
        out(parts, dt);
    }

    void qpm(const std::array<double, 4>& target, const std::string& label)
    {
        out("M400");
        out("SET_VELOCITY_LIMIT ACCEL=" + py_fixed(plan.o.park_accel, 0) + " ACCEL_TO_DECEL=" + py_fixed(plan.o.park_accel / 2.0, 0));
        out("; FARM_PARK " + label);
        std::string line = "QUADRO_PARALLEL_MOVE";
        for (int t = 0; t < 4; ++t)
            line += " T" + std::to_string(t) + "=" + py_fixed(target[t], 5);
        line += " SPEED=" + py_fixed(plan.o.parallel_speed, 0) + " MIN_CLEARANCE=" + py_fixed(p.min_clearance, 2);
        double dt = 0;
        if (have_carriage) {
            double span = 0;
            for (int t = 0; t < 4; ++t)
                span = std::max(span, std::abs(target[t] - carriage[t]));
            dt = plan.o.parallel_speed > 0 ? span / plan.o.parallel_speed : 0.0;
        }
        out(line, dt);
        for (int t = 0; t < 4; ++t)
            carriage[t] = target[t];
        have_carriage = true;
        have_pos[0] = have_pos[1] = false;
        out("M400");
    }

    void set_fans(const std::vector<int>& tools, double s255)
    {
        for (int t : tools) {
            const double v = std::nearbyint((s255 / 255.0) * 10000.0) / 10000.0;
            if (fan[t] != v) {
                std::string speed = py_fixed(v, 4);
                while (!speed.empty() && speed.back() == '0')
                    speed.pop_back();
                if (!speed.empty() && speed.back() == '.')
                    speed.pop_back();
                if (speed.empty())
                    speed = "0";
                out("SET_FAN_SPEED FAN=" + p.extruders[t].fan + " SPEED=" + speed);
                fan[t] = v;
            }
        }
    }

    void lift_to(double zz)
    {
        if (!have_z || zz > z + 1e-9)
            g1(nullptr, nullptr, &zz, nullptr, &lift_f);
    }

    double safe_z(const std::vector<int>& tools, double clearance) const
    {
        double oz = -1e300;
        for (int t : tools)
            oz = std::max(oz, plan.offsets[t][2]);
        const double need = top_phys + oz + clearance;
        return std::ceil(need * 1000.0 - 1e-6) / 1000.0;
    }

    void retract(const std::vector<int>& tools, double amount)
    {
        if (amount > 1e-9) {
            const double e = -amount;
            g1(nullptr, nullptr, nullptr, &e, &retract_f);
            for (int t : tools)
                level[t] += amount;
        }
    }

    std::vector<double> breakpoints(int L, int t_ref, bool t_none, const ESlot& slot, const Move& mv, double layer_z)
    {
        const double maxseg = plan.o.max_segment;
        const double tol = plan.o.lin_tol;
        const double minseg = plan.o.min_segment;
        const double Lxy = mv.xy_len();
        auto surf = [&](double a) {
            const double x = mv.x0 + (mv.x - mv.x0) * a;
            const double y = mv.y0 + (mv.y - mv.y0) * a;
            return plan.zbase(L, t_ref, x + slot.dx, y + slot.dy, t_none);
        };
        const int n = std::max(1, (int)std::ceil(Lxy / maxseg - 1e-9));
        std::vector<std::pair<double, double>> pts;
        for (int k = 0; k <= n; ++k)
            pts.push_back({k / (double)n, surf(k / (double)n)});
        std::vector<std::pair<double, double>> done;
        done.push_back(pts[0]);
        std::vector<std::pair<std::pair<double, double>, std::pair<double, double>>> stack;
        for (int i = (int)pts.size() - 2; i >= 0; --i)
            stack.push_back({pts[i], pts[i + 1]});
        while (!stack.empty()) {
            auto seg = stack.back();
            stack.pop_back();
            const double a0 = seg.first.first, z0 = seg.first.second, a1 = seg.second.first, z1 = seg.second.second;
            if ((a1 - a0) * Lxy > 2 * minseg) {
                const double am = 0.5 * (a0 + a1);
                const double zm = surf(am);
                double err = std::abs(zm - 0.5 * (z0 + z1));
                if (err <= tol && (a1 - a0) * Lxy > 1.0) {
                    for (double q : {0.25, 0.75}) {
                        const double aq = a0 + (a1 - a0) * q;
                        err = std::max(err, std::abs(surf(aq) - (z0 + (z1 - z0) * q)));
                    }
                }
                if (err > tol) {
                    stack.push_back({{am, zm}, {a1, z1}});
                    stack.push_back({{a0, z0}, {am, zm}});
                    continue;
                }
            }
            done.push_back({a1, z1});
        }
        zs.clear();
        std::vector<double> fr;
        for (const auto& item : done) {
            fr.push_back(item.first);
            zs.push_back(item.second);
        }
        (void)layer_z;
        return fr;
    }

    void block(int L, const ESlot& slot, const std::vector<int>& tools, bool copy)
    {
        const Block& b = m.blocks[L - 1];
        const int t_ref = copy ? 0 : tools[0];
        const bool t_none = copy;
        const Move mv0 = b.moves()[0];
        const double sx = mv0.x0, sy = mv0.y0;
        auto cmd = plan.cmd_xy(tools[0], slot, sx, sy, copy);
        const double px = sx + slot.dx, py = sy + slot.dy;
        const double zt = safe_z(tools, plan.o.travel_clearance);
        lift_to(zt);
        const double acc = L == 1 ? first_travel_acc : travel_acc;
        out("SET_VELOCITY_LIMIT ACCEL=" + py_fixed(acc, 0) + " ACCEL_TO_DECEL=" + py_fixed(acc / 2.0, 0));
        out("; FARM_TRANSFER");
        g1(&cmd.first, &cmd.second, nullptr, nullptr, &travel_f);
        const double z0 = plan.zbase(L, t_ref, px, py, t_none) + (mv0.z0 - b.z);
        g1(nullptr, nullptr, &z0, nullptr, &descend_f);
        std::string tools_s;
        for (size_t i = 0; i < tools.size(); ++i) {
            if (i) tools_s += ",";
            tools_s += std::to_string(tools[i]);
        }
        out("; FARM_PART layer=" + std::to_string(L) + " slot=" + std::to_string(slot.index) + " tools=" + tools_s);
        double lvmin = 1e300, lvmax = -1e300;
        for (int t : tools) {
            lvmin = std::min(lvmin, level[t]);
            lvmax = std::max(lvmax, level[t]);
        }
        if (lvmax - lvmin > 1e-6)
            throw std::runtime_error("synchronized extruders have unequal retraction state");
        if (level[tools[0]] > 1e-9) {
            const double e = std::nearbyint(level[tools[0]] * 1e5) / 1e5;
            const double f = b.deretract_f != 0 ? b.deretract_f : retract_f;
            g1(nullptr, nullptr, nullptr, &e, &f);
            for (int t : tools)
                level[t] = 0;
        }
        if (!b.accel_at_start.empty())
            out(b.accel_at_start);
        set_fans(tools, b.fan_at_start);
        for (const Item& it : b.items) {
            if (!it.move) {
                if (it.cmd.kind == "accel")
                    out(it.cmd.text);
                else if (it.cmd.kind == "fan")
                    set_fans(tools, std::strtod(it.cmd.text.c_str() + 4, nullptr));
                else if (it.cmd.kind == "comment" && it.cmd.text.rfind(";TYPE:", 0) == 0)
                    out(it.cmd.text);
                continue;
            }
            const Move& mv = it.mv;
            if (plan.o.mirror && !copy && tools[0] == 1 &&
                mv.kind != "extrude" && mv.kind != "travel" && mv.kind != "wipe" &&
                mv.kind != "retract" && mv.kind != "deretract" && mv.kind != "zmove")
                throw std::runtime_error(std::string(quadro_mode_title(QuadroProductionMode::Mirror)) + " does not support move '" + mv.kind + "'");
            if (mv.kind == "retract" || mv.kind == "deretract") {
                g1(nullptr, nullptr, nullptr, &mv.e, &mv.f);
                for (int t : tools) {
                    level[t] -= mv.e;
                    if (std::abs(level[t]) < 5e-5)
                        level[t] = 0;
                }
                continue;
            }
            if (mv.kind == "zmove") {
                const double zz = plan.zbase(L, t_ref, mv.x + slot.dx, mv.y + slot.dy, t_none) + (mv.z - b.z);
                g1(nullptr, nullptr, &zz, nullptr, &mv.f);
                continue;
            }
            const std::vector<double> fr = breakpoints(L, t_ref, t_none, slot, mv, b.z);
            const int n = (int)fr.size() - 1;
            for (int k = 1; k <= n; ++k) {
                const double a0 = fr[k - 1], a1 = fr[k];
                const double ex = mv.x0 + (mv.x - mv.x0) * a1;
                const double ey = mv.y0 + (mv.y - mv.y0) * a1;
                const double ez = mv.z0 + (mv.z - mv.z0) * a1;
                auto XY = plan.cmd_xy(tools[0], slot, ex, ey, copy);
                const double Z = zs[k] + (ez - b.z);
                double e = 0;
                const double* ep = nullptr;
                if (mv.kind == "extrude") {
                    e = mv.e * (a1 - a0);
                    if (1 < L && L <= plan.foundation_layers) {
                        const double mx = mv.x0 + (mv.x - mv.x0) * (a0 + a1) / 2.0;
                        const double my = mv.y0 + (mv.y - mv.y0) * (a0 + a1) / 2.0;
                        const double h = plan.thickness(L, t_ref, mx + slot.dx, my + slot.dy);
                        e *= flow_area(h, mv.width) / flow_area(b.height, mv.width);
                    }
                    for (int t : tools) {
                        const double tip = Z - plan.offsets[t][2];
                        if (tip > top_phys)
                            top_phys = tip;
                    }
                    ep = &e;
                } else if (mv.kind == "wipe") {
                    e = mv.e * (a1 - a0);
                    for (int t : tools)
                        level[t] -= e;
                    ep = &e;
                }
                g1(&XY.first, &XY.second, &Z, ep, &mv.f);
            }
        }
        for (int t : tools) {
            if (std::abs(level[t] - retract_len) < 5e-5)
                level[t] = retract_len;
        }
    }

    std::string run()
    {
        const int F = plan.foundation_layers;
        const double temp = m.nozzle_temp, bed = m.bed_temp;
        const int nL = m.layer_count();
        const auto& slots = plan.slots;
        std::vector<ESlot> order_rev(slots.rbegin(), slots.rend());
        const std::vector<int> H = plan.o.heads;
        const int n = (int)slots.size() * (int)H.size();
        auto in_heads = [&](int t) { return std::find(H.begin(), H.end(), t) != H.end(); };
        out("; Quadro Print Studio 0.1.0 - " + plan.o.title);
        out("; CANDIDATE OUTPUT - software-verified only, NOT validated on hardware.");
        out("; copies=" + std::to_string(n) + " (" + std::to_string((int)H.size()) + " heads x " + std::to_string(slots.size()) + ") layers=" + std::to_string(nL) +
            " foundation_layers=" + std::to_string(F) + " preset=auto");
        if ((int)H.size() < 4) {
            std::string printing, parked;
            for (int t : H) {
                if (!printing.empty()) printing += ",";
                printing += "T" + std::to_string(t);
            }
            for (int t = 0; t < 4; ++t) {
                if (in_heads(t))
                    continue;
                if (!parked.empty()) parked += ",";
                parked += "T" + std::to_string(t);
            }
            out("; printing heads: " + printing + "; parked for the whole print: " + parked);
        }
        out("; slice_sha256=" + input_sha + " profile_fingerprint=" + profile_fp + " mesh=" + p.mesh_name);
        std::string offs = "; tool offsets (x,y,z) applied in coordinates:";
        for (int t = 0; t < 4; ++t)
            offs += " T" + std::to_string(t) + "=(" + py_fixed(plan.offsets[t][0], 4) + "," + py_fixed(plan.offsets[t][1], 4) + "," + py_fixed(plan.offsets[t][2], 4) + ")";
        out(offs);
        out("; bed mesh embedded in Z (runtime mesh cleared; restored at end). Do not enable runtime bed mesh.");
        // Studio writes SET_PRESSURE_ADVANCE for every head even when the slice
        // set none, using ADVANCE=0. That would replace the printer's per-head
        // values. When the slice has no PA, Farm leaves those printer values
        // alone and records the choice here. A slice that sets PA still writes
        // the same four commands as Studio.
        if (!m.has_pa && plan.o.omit_pa_when_unset)
            out("; pressure advance: printer per-head values (not set by file)");
        out("G90");
        out("M83");
        out("M220 S100");
        out("M221 S100");
        const char* extr[] = {"extruder", "extruder1", "extruder2", "extruder3"};
        for (int t = 0; t < 4; ++t)
            out(std::string("SYNC_EXTRUDER_MOTION EXTRUDER=") + extr[t] + " MOTION_QUEUE=" + extr[t]);
        out("_PRINT_HOME TEMP=" + py_fixed(temp, 0) + " BED_TEMP=" + py_fixed(bed, 0));
        out("G90");
        out("M83");
        out("BED_MESH_CLEAR");
        out("SET_GCODE_OFFSET X=0 Y=0 Z=0 MOVE=0");
        const double start_z = plan.o.start_z, start_f = 900;
        g1(nullptr, nullptr, &start_z, nullptr, &start_f);
        out("M190 S" + py_fixed(bed, 0));
        qpm(plan.park_home, "park-at-endstop-positions");
        for (int t = 0; t < 4; ++t) {
            mark("standby_T" + std::to_string(t));
            const double standby = in_heads(t) ? plan.o.standby_temp : 0.0;
            out("M104 T" + std::to_string(t) + " S" + py_fixed(standby, 0));
            if (m.has_pa || !plan.o.omit_pa_when_unset)
                out(std::string("SET_PRESSURE_ADVANCE EXTRUDER=") + extr[t] + " ADVANCE=" + py_repr(m.has_pa ? m.pressure_advance : 0.0));
            set_fans({t}, 0.0);
        }
        out("SET_PRINT_STATS_INFO TOTAL_LAYER=" + std::to_string(nL) + " CURRENT_LAYER=1");

        const bool timed = plan.o.timed_preheat;
        const double pre_t = m.config.count("preheat_time") ? m.config.at("preheat_time") : 0.0;
        for (size_t ai = 0; ai < H.size(); ++ai) {
            const int a = H[ai];
            out("; ===== FOUNDATION T" + std::to_string(a) + ": layers 1.." + std::to_string(F) + ", " + std::to_string(slots.size()) + " slots =====");
            if (!(timed && ai > 0))
                out("M104 T" + std::to_string(a) + " S" + py_fixed(temp, 0));
            const double zp = std::max(safe_z({0, 1, 2, 3}, plan.o.park_clearance), plan.o.start_z);
            lift_to(zp);
            std::array<double, 4> pos4{};
            for (int t = 0; t < 4; ++t) {
                if (t < a)
                    pos4[t] = plan.left_stack[t];
                else if (t > a)
                    pos4[t] = plan.right_stack[t];
                else
                    pos4[t] = plan.purge[a].x0 + plan.offsets[a][0];
            }
            for (int t = 0; t < 4; ++t) {
                if (t < a && plan.park_home[t] <= pos4[t])
                    pos4[t] = plan.park_home[t];
                if (t > a && plan.park_home[t] >= pos4[t])
                    pos4[t] = plan.park_home[t];
            }
            qpm(pos4, "arrange-T" + std::to_string(a));
            out("SET_DUAL_CARRIAGE CARRIAGE=carriage_t" + std::to_string(a) + " MODE=PRIMARY");
            out(std::string("ACTIVATE_EXTRUDER EXTRUDER=") + extr[a]);
            out("SET_GCODE_OFFSET X=0 Y=0 Z=0 MOVE=0");
            out("G90");
            out("M83");
            const auto& pg = plan.purge[a];
            const double ycmd = pg.y + plan.offsets[a][1];
            const double yf = 12000;
            g1(nullptr, &ycmd, nullptr, nullptr, &yf);
            if (timed && ai > 0)
                schedule_preheat(a, temp, pre_t, "standby_T" + std::to_string(a));
            out("M109 T" + std::to_string(a) + " S" + py_fixed(temp, 0));
            out("; FARM_PURGE tool=" + std::to_string(a));
            const double x0p = pg.x0;
            auto z_at = [&](double xp) { return plan.layer_z[0] + p.mesh.z(xp, pg.y) + plan.offsets[a][2]; };
            const double zpur = z_at(x0p), zf = 450;
            g1(nullptr, nullptr, &zpur, nullptr, &zf);
            const int steps = (int)std::nearbyint(plan.o.purge_length / plan.o.purge_step);
            for (int k = 1; k <= steps; ++k) {
                const double xp = x0p + k * plan.o.purge_length / steps;
                const double xx = xp + plan.offsets[a][0];
                const double zz = z_at(xp);
                const double ee = plan.o.purge_e_per_mm * plan.o.purge_length / steps;
                const double ff = plan.o.purge_feed;
                g1(&xx, nullptr, &zz, &ee, &ff);
            }
            top_phys = std::max(top_phys, plan.layer_z[0] + std::max(p.mesh.z(x0p, pg.y), p.mesh.z(pg.x1, pg.y)));
            level[a] = 0;
            retract({a}, retract_len);
            out("; FARM_PURGE_END");
            for (int L = 1; L <= F; ++L) {
                auto git = m.gap_events.find(L);
                if (git != m.gap_events.end()) {
                    for (const Cmd& c : git->second)
                        if (c.kind == "fan")
                            set_fans({a}, std::strtod(c.text.c_str() + 4, nullptr));
                }
                const auto& order = (L % 2 == 1) ? slots : order_rev;
                for (const ESlot& s : order)
                    block(L, s, {a}, false);
            }
            retract({a}, toolchange_retract - level[a]);
            const double zp2 = safe_z({0, 1, 2, 3}, plan.o.park_clearance);
            lift_to(zp2);
            qpm(plan.park_home, "park-after-T" + std::to_string(a));
            if (a != H.back())
                out("M104 T" + std::to_string(a) + " S" + py_fixed(plan.o.standby_temp, 0));
        }

        out(std::string("; ===== ") + (plan.o.mirror ? "MIRROR MODE" : "COPY MODE") + ": layers " + std::to_string(F + 1) + ".." + std::to_string(nL) + ", " + std::to_string((int)H.size()) + " heads synchronized =====");
        for (int t : H)
            out("M104 T" + std::to_string(t) + " S" + py_fixed(temp, 0));
        for (int t : H)
            out("M109 T" + std::to_string(t) + " S" + py_fixed(temp, 0));
        const ESlot& first_slot = ((F + 1) % 2 == 1) ? slots.front() : order_rev.front();
        const Block& cb = m.blocks[F];
        const Move cm0 = cb.moves()[0];
        auto entry = plan.cmd_xy(0, first_slot, cm0.x0, cm0.y0, true);
        std::array<double, 4> cpos{};
        for (int t = 0; t < 4; ++t) {
            if (!in_heads(t))
                cpos[t] = plan.park_home[t];
            else if (plan.o.mirror && t == 1)
                cpos[t] = 2.0 * plan.mirror_axis - entry.first + plan.offsets[1][0];
            else if (plan.o.mirror)
                cpos[t] = entry.first + plan.offsets[t][0];
            else
                cpos[t] = entry.first + plan.copy_delta[t];
        }
        qpm(cpos, plan.o.mirror ? "mirror-entry" : "copy-entry");
        const int primary = H.front();
        out("SET_DUAL_CARRIAGE CARRIAGE=carriage_t" + std::to_string(primary) + " MODE=PRIMARY");
        out(std::string("ACTIVATE_EXTRUDER EXTRUDER=") + extr[primary]);
        out("SET_GCODE_OFFSET X=0 Y=0 Z=0 MOVE=0");
        out("G90");
        out("M83");
        for (size_t i = 1; i < H.size(); ++i) {
            out("SET_DUAL_CARRIAGE CARRIAGE=carriage_t" + std::to_string(H[i]) + (plan.o.mirror ? " MODE=MIRROR" : " MODE=COPY"));
            out(std::string("SYNC_EXTRUDER_MOTION EXTRUDER=") + extr[H[i]] + " MOTION_QUEUE=" + extr[primary]);
        }
        for (int L = F + 1; L <= nL; ++L) {
            out("SET_PRINT_STATS_INFO TOTAL_LAYER=" + std::to_string(nL) + " CURRENT_LAYER=" + std::to_string(L));
            auto git = m.gap_events.find(L);
            if (git != m.gap_events.end()) {
                for (const Cmd& c : git->second)
                    if (c.kind == "fan")
                        set_fans(H, std::strtod(c.text.c_str() + 4, nullptr));
            }
            const auto& order = (L % 2 == 1) ? slots : order_rev;
            for (const ESlot& s : order)
                block(L, s, H, true);
        }
        for (const auto& kv : m.gap_events) {
            if (kv.first > nL) {
                for (const Cmd& c : kv.second)
                    if (c.kind == "fan")
                        set_fans(H, std::strtod(c.text.c_str() + 4, nullptr));
            }
        }
        auto unsync_and_release = [&]() {
            out("M400");
            for (int t = 0; t < 4; ++t)
                out(std::string("SYNC_EXTRUDER_MOTION EXTRUDER=") + extr[t] + " MOTION_QUEUE=" + extr[t]);
            out("SET_DUAL_CARRIAGE CARRIAGE=carriage_t0 MODE=PRIMARY");
            out("ACTIVATE_EXTRUDER EXTRUDER=extruder");
            out("SET_GCODE_OFFSET X=0 Y=0 Z=0 MOVE=0");
            out("G90");
            out("M83");
            for (int t = 1; t <= 3; ++t)
                out("SET_DUAL_CARRIAGE CARRIAGE=carriage_t" + std::to_string(t) + " MODE=INACTIVE");
        };
        // Mirror firmware keeps reflecting every later XY move, so leave Mirror
        // before the end lift, park and any other non-print motion.
        if (plan.o.mirror)
            unsync_and_release();
        out("; ===== END =====");
        lift_to(safe_z(H, plan.o.park_clearance));
        if (!plan.o.mirror)
            unsync_and_release();
        else
            out("M400");
        qpm(plan.park_home, "final-park");
        out("TURN_OFF_HEATERS");
        for (int t = 0; t < 4; ++t) {
            out("SET_FAN_SPEED FAN=" + p.extruders[t].fan + " SPEED=0");
            fan[t] = 0;
        }
        out("BED_MESH_PROFILE LOAD=" + p.mesh_name);
        out("M82");
        out("M117 " + plan.o.title + " complete");
        std::string text;
        for (const std::string& line : lines)
            text += line + "\n";
        return text;
    }
};

} // namespace

static int foundation_layers_for(double head_delta, double layer_height, double nozzle, int layer_count, std::string& error,
                                 const std::string& mode)
{
    error.clear();
    const double hmin = 0.2 * nozzle;
    const double hmax = 0.75 * nozzle;
    const double pay = std::min(hmax - layer_height, layer_height - hmin);
    // 0.75 * 0.4 is not exact in binary, so a layer equal to hmax can leave a
    // pay a few ulps above zero. Treat that as no remaining margin.
    if (pay <= 1e-9) {
        error = "This layer height is not suitable for " + mode + ".";
        return 0;
    }
    const double steps = (head_delta / 2.0) / pay;
    const int extra = (int)std::ceil(steps - 1e-9);
    const int foundation = std::max(k_quadro_farm_foundation_min, 1 + extra);
    if (foundation > k_quadro_farm_foundation_max) {
        char text[360];
        std::snprintf(text, sizeof(text),
                      "Head difference %.2f mm; %d foundation layers can absorb at most %.2f mm.",
                      head_delta, k_quadro_farm_foundation_max,
                      2.0 * (k_quadro_farm_foundation_max - 1) * pay);
        error = text;
        return foundation;
    }
    if (layer_count > 0 && layer_count < foundation + 1) {
        char text[240];
        std::snprintf(text, sizeof(text),
                      "The model has %d layers; a %d-layer foundation needs at least %d layers.",
                      layer_count, foundation, foundation + 1);
        error = text;
        return foundation;
    }
    return foundation;
}

int quadro_farm_foundation_layers(double head_delta, double layer_height, double nozzle, int layer_count, std::string& error)
{
    return foundation_layers_for(head_delta, layer_height, nozzle, layer_count, error, quadro_mode_title(QuadroProductionMode::Farm));
}

namespace {

void publish_plan(QuadroFarmPlan& out, const FarmPlan& plan, const SliceModel& model, int count, int foundation, double head_delta,
                  double layer_height, double nozzle, const std::string& fingerprint)
{
    out = {};
    out.count = count;
    out.sync_pitch = plan.sync_pitch;
    out.min_gap = plan.o.min_gap;
    out.from_engine = true;
    out.foundation_layers = foundation;
    out.head_delta = head_delta;
    out.layer_height = layer_height;
    out.nozzle = nozzle;
    out.fingerprint = fingerprint;
    out.heads = plan.o.heads;
    out.copy_delta = plan.copy_delta;
    out.mirror = plan.o.mirror;
    out.mirror_axis = plan.mirror_axis;
    const double fx0 = model.bbox_extrude[0], fy0 = model.bbox_extrude[1], fx1 = model.bbox_extrude[2], fy1 = model.bbox_extrude[3];
    for (int t : plan.o.heads) {
        for (const ESlot& s : plan.slots) {
            QuadroFarmSlot slot;
            slot.index = s.index + t * (int)plan.slots.size();
            slot.tool = t;
            const double dyp = s.dy - plan.offsets[t][1];
            if (plan.o.mirror && t == 1) {
                slot.x0 = 2.0 * plan.mirror_axis - (fx1 + s.dx);
                slot.x1 = 2.0 * plan.mirror_axis - (fx0 + s.dx);
            } else {
                const double dxp = s.dx + plan.sync_pitch * t;
                slot.x0 = fx0 + dxp;
                slot.x1 = fx1 + dxp;
            }
            slot.y0 = fy0 + dyp;
            slot.y1 = fy1 + dyp;
            out.slots.push_back(slot);
        }
    }
}

// Chooses the foundation count for Farm, Copy and Mirror.
// opt selects the Copy/Mirror layout and samples the printed cmd_xy positions.
// forced > 0 keeps that count. Otherwise F comes from the sampled head difference
// and rises while only the foundation thickness check fails.
// preview_layers >= 0 is the preview path: it has no sliced layers, so it returns
// the layout and skips the thickness check.
bool plan_count(const SliceModel& model, const QuadroMachineProfile& profile, int count, double layer_height, double nozzle,
                FarmPlan& plan, Diags& diags, double& head_delta, int& foundation, const PlanOpt* opt = nullptr, int forced = 0,
                int preview_layers = -1)
{
    FarmPlan layout;
    Diags layout_diags;
    if (!layout_slots(model, profile, count, layout, layout_diags, opt)) {
        diags = layout_diags;
        return false;
    }
    const bool preview = preview_layers >= 0;
    const int layer_count = preview ? preview_layers : model.layer_count();
    if (preview)
        plan = layout;
    head_delta = sample_head_delta(layout, model.bbox_extrude, opt != nullptr);
    if (forced > 0) {
        foundation = forced;
    } else {
        std::string foundation_error;
        foundation = foundation_layers_for(head_delta, layer_height, nozzle, layer_count, foundation_error, layout.o.title);
        if (!foundation_error.empty()) {
            const char* code = foundation_error.find("layer height") != std::string::npos ? "PLAN_LAYER_HEIGHT"
                : (foundation_error.find("foundation needs") != std::string::npos ? "PLAN_FOUNDATION" : "PLAN_FOUNDATION_RANGE");
            diags.error(code, foundation_error);
            return false;
        }
    }
    if (preview)
        return true;
    for (;;) {
        Diags trial;
        FarmPlan candidate;
        if (make_plan(model, profile, count, foundation, candidate, trial, opt)) {
            plan = candidate;
            return true;
        }
        if (forced > 0 || !trial.only_errors("PLAN_FOUNDATION_THICKNESS") || foundation >= k_quadro_farm_foundation_max) {
            diags = trial;
            return false;
        }
        ++foundation;
    }
}

bool profile_blocks_every_count(const Diags& diags)
{
    return diags.has_error("PLAN_TEMP") || diags.has_error("PLAN_NOZZLE") || diags.has_error("PLAN_FILAMENT") ||
           diags.has_error("PLAN_LAYER_HEIGHT");
}

int estimate_model_copies(const SliceModel& model, const QuadroMachineProfile& profile)
{
    double bx0, by0, bx1, by1;
    bed_bounds(model, bx0, by0, bx1, by1);
    const double ux0 = std::max(bx0, profile.mesh.min_x);
    const double ux1 = std::min(bx1, profile.mesh.max_x);
    const double uy0 = std::max(by0, profile.mesh.min_y);
    const double uy1 = std::min(by1, profile.mesh.max_y);
    const double width = std::max(model.bbox_extrude[2] - model.bbox_extrude[0], model.bbox_motion[2] - model.bbox_motion[0]);
    const double height = std::max(model.bbox_extrude[3] - model.bbox_extrude[1], model.bbox_motion[3] - model.bbox_motion[1]);
    return quadro_farm_estimate_copy_count(ux1 - ux0, uy1 - uy0, width, height, 2.0);
}

template<typename FitFn>
int largest_fitting_count(int start, FitFn&& fits)
{
    start = std::min(k_quadro_farm_count_cap, std::max(4, (start / 4) * 4));
    int best = 0;
    if (fits(start)) {
        best = start;
        for (int count = start + 4; count <= k_quadro_farm_count_cap; count += 4) {
            if (!fits(count))
                break;
            best = count;
        }
        return best;
    }
    int lo = 1;
    int hi = start / 4 - 1;
    while (lo <= hi) {
        const int mid = (lo + hi) / 2;
        if (fits(mid * 4)) {
            best = mid * 4;
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }
    return best;
}

// Largest multiple of 4 whose centered slots the foundation can still print.
int foundation_fit_copies(const SliceModel& model, const QuadroMachineProfile& profile, double layer_height, double nozzle,
                          int layer_count)
{
    const auto started = std::chrono::steady_clock::now();
    const int start = estimate_model_copies(model, profile);
    const int layout_max = largest_fitting_count(start, [&](int count) {
        FarmPlan layout;
        Diags diags;
        return layout_slots(model, profile, count, layout, diags);
    });
    int fit = 0;
    for (int count = layout_max; count >= 4; count -= 4) {
        FarmPlan layout;
        Diags diags;
        if (!layout_slots(model, profile, count, layout, diags))
            continue;
        const double head_delta = sample_head_delta(layout, model.bbox_extrude);
        std::string error;
        quadro_farm_foundation_layers(head_delta, layer_height, nozzle, layer_count, error);
        if (error.empty()) {
            fit = count;
            break;
        }
    }
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
    BOOST_LOG_TRIVIAL(info) << "[FarmTiming] foundation_fit_copies ms=" << ms << " start=" << start << " fit=" << fit;
    return fit;
}

void append_fit_copies(std::string& error, int fit_count)
{
    char text[80];
    std::snprintf(text, sizeof(text), " At most %d copies fit on this mesh.", fit_count);
    error += text;
}

} // namespace

bool quadro_farm_generate_gcode(const std::string& slice_path, const QuadroMachineProfile& profile, int count,
                                std::string& gcode, std::string& error, QuadroFarmPlan* plan_out)
{
    Diags diags;
    SliceModel model;
    if (!load_slice(slice_path, model, diags)) {
        error = diags.all_errors().empty() ? "Farm Mode could not read the sliced G-code." : diags.all_errors();
        return false;
    }
    if (profile.mesh.matrix.empty()) {
        error = "Farm Mode has no built bed mesh.";
        return false;
    }
    const double layer_height = model.config.at("layer_height");
    const double nozzle = model.config.at("nozzle_diameter");
    int chosen = count;
    int foundation = 0;
    double head_delta = 0;
    FarmPlan plan;
    if (chosen <= 0) {
        const auto started = std::chrono::steady_clock::now();
        bool found = false;
        Diags last;
        const int start = estimate_model_copies(model, profile);
        const int layout_max = largest_fitting_count(start, [&](int c) {
            FarmPlan layout;
            Diags layout_diags;
            return layout_slots(model, profile, c, layout, layout_diags);
        });
        for (int c = layout_max; c >= 4; c -= 4) {
            Diags trial;
            FarmPlan candidate;
            double trial_delta = 0;
            int trial_foundation = 0;
            if (plan_count(model, profile, c, layer_height, nozzle, candidate, trial, trial_delta, trial_foundation)) {
                chosen = c;
                plan = candidate;
                head_delta = trial_delta;
                foundation = trial_foundation;
                found = true;
                break;
            }
            last = trial;
            if (profile_blocks_every_count(trial) || trial.has_error("PLAN_FOUNDATION_RANGE") || trial.has_error("PLAN_FOUNDATION"))
                break;
        }
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
        BOOST_LOG_TRIVIAL(info) << "[FarmTiming] generate count search ms=" << ms << " start=" << start << " fit=" << (found ? chosen : 0);
        if (!found) {
            error = last.all_errors().empty() ? "Farm Mode copies do not fit." : last.all_errors();
            if (last.has_error("PLAN_FOUNDATION_RANGE"))
                append_fit_copies(error, foundation_fit_copies(model, profile, layer_height, nozzle, model.layer_count()));
            return false;
        }
    } else if (!plan_count(model, profile, chosen, layer_height, nozzle, plan, diags, head_delta, foundation)) {
        error = diags.all_errors().empty() ? "Farm Mode plan failed." : diags.all_errors();
        if (diags.has_error("PLAN_FOUNDATION_RANGE"))
            append_fit_copies(error, foundation_fit_copies(model, profile, layer_height, nozzle, model.layer_count()));
        return false;
    }
    boost::nowide::ifstream in(slice_path, std::ios::binary);
    std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    try {
        FarmGenerator gen(model, profile, plan, sha256_hex(bytes), profile.fingerprint);
        gcode = gen.run();
    } catch (const std::exception& ex) {
        error = ex.what();
        return false;
    }
    if (plan_out)
        publish_plan(*plan_out, plan, model, chosen, foundation, head_delta, layer_height, nozzle, profile.fingerprint);
    return true;
}

bool quadro_engine_generate_gcode(const std::string& slice_path, const QuadroMachineProfile& profile, const QuadroEngineCall& call,
                                  std::string& gcode, std::string& error, QuadroFarmPlan* plan_out)
{
    Diags diags;
    SliceModel model;
    if (!load_slice(slice_path, model, diags, call.title, int(call.heads.size()))) {
        error = diags.all_errors().empty() ? "The sliced G-code could not be read." : diags.all_errors();
        const std::string mirror_title = quadro_mode_title(QuadroProductionMode::Mirror);
        if (call.mirror && (error.find("arc") != std::string::npos || error.find("G2") != std::string::npos || error.find("G3") != std::string::npos))
            error = mirror_title + " does not support arc moves (G2/G3).";
        else if (call.mirror && error.find("not supported") != std::string::npos)
            error = mirror_title + " rejected an unsupported command: " + error;
        return false;
    }
    if (profile.mesh.matrix.empty()) {
        error = "The printer profile has no built bed mesh.";
        return false;
    }
    PlanOpt o;
    o.heads = call.heads;
    o.count = call.count;
    o.foundation_layers = call.foundation_layers;
    o.standby_temp = call.standby_temp;
    o.timed_preheat = call.timed_preheat;
    o.omit_pa_when_unset = call.omit_pa_when_unset;
    o.mirror = call.mirror;
    o.title = call.title;
    const double layer_height = model.config.at("layer_height");
    const double nozzle = model.config.at("nozzle_diameter");
    FarmPlan plan;
    int foundation = 0;
    double head_delta = 0;
    if (!plan_count(model, profile, call.count, layer_height, nozzle, plan, diags, head_delta, foundation, &o, call.foundation_layers)) {
        error = diags.all_errors().empty() ? "The copies do not fit." : diags.all_errors();
        return false;
    }
    boost::nowide::ifstream in(slice_path, std::ios::binary);
    std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    try {
        FarmGenerator gen(model, profile, plan, sha256_hex(bytes), profile.fingerprint);
        gcode = gen.run();
    } catch (const std::exception& ex) {
        error = ex.what();
        return false;
    }
    if (plan_out)
        publish_plan(*plan_out, plan, model, call.count, foundation, head_delta, layer_height, nozzle, profile.fingerprint);
    return true;
}

QuadroFarmPlan quadro_engine_preview_plan(const QuadroMachineProfile& profile, const QuadroModelFootprint& footprint,
                                          const QuadroEngineCall& call, double first_layer_z, double layer_height, double nozzle,
                                          double model_height, const std::string& printable_area)
{
    QuadroFarmPlan out;
    if (!profile.ok) {
        out.errors = profile.errors;
        if (out.errors.empty())
            out.errors.push_back({"PROFILE_OFFLINE", "The printer calibration is missing."});
        return out;
    }
    if (profile.mesh.matrix.empty()) {
        out.errors.push_back({"PROFILE_MESH_INVALID", "The saved bed mesh cannot be read."});
        return out;
    }
    if (footprint.empty()) {
        const std::string title = quadro_mode_title(call.mirror ? QuadroProductionMode::Mirror : QuadroProductionMode::Copy);
        out.errors.push_back({"SLICE_EMPTY", title + " needs one model on the plate."});
        return out;
    }

    SliceModel model;
    model.bbox_extrude[0] = model.bbox_motion[0] = footprint.min_x;
    model.bbox_extrude[1] = model.bbox_motion[1] = footprint.min_y;
    model.bbox_extrude[2] = model.bbox_motion[2] = footprint.max_x;
    model.bbox_extrude[3] = model.bbox_motion[3] = footprint.max_y;
    model.printable_area = printable_area;
    model.config["filament_diameter"] = profile.extruders[0].filament_diameter > 0 ? profile.extruders[0].filament_diameter : 1.75;
    Block first;
    first.z = first_layer_z > 0 ? first_layer_z : 0.2;
    model.blocks.push_back(first);
    const double layer = layer_height > 0 ? layer_height : first.z;
    const double used_nozzle = nozzle > 0 ? nozzle : profile.extruders[0].nozzle_diameter;
    int layer_count = 0;
    if (model_height > 0 && layer > 0)
        layer_count = std::max(1, (int)std::ceil(model_height / layer - 1e-9));

    PlanOpt o;
    o.heads = call.heads;
    o.count = call.count;
    o.foundation_layers = call.foundation_layers;
    o.standby_temp = call.standby_temp;
    o.timed_preheat = call.timed_preheat;
    o.omit_pa_when_unset = call.omit_pa_when_unset;
    o.mirror = call.mirror;
    o.title = call.title;
    FarmPlan layout;
    Diags diags;
    double head_delta = 0;
    int foundation = 0;
    const bool planned = plan_count(model, profile, call.count, layer, used_nozzle, layout, diags, head_delta, foundation, &o,
                                    call.foundation_layers, layer_count);
    if (layout.slots.empty()) {
        out.errors.push_back({"PLAN_DOES_NOT_FIT", diags.all_errors().empty() ? "The copies do not fit the measured bed area." : diags.all_errors()});
        return out;
    }
    publish_plan(out, layout, model, call.count, foundation, head_delta, layer, used_nozzle, profile.fingerprint);
    out.from_engine = false;
    if (!planned) {
        for (const Diag& d : diags.items)
            if (d.severity == "error")
                out.errors.push_back({d.code, d.message});
    }
    return out;
}

QuadroFarmPlan quadro_farm_preview_plan(const QuadroMachineProfile& profile, const QuadroModelFootprint& footprint,
                                        int requested_count, double first_layer_z, double layer_height, double nozzle,
                                        double model_height, const std::string& printable_area)
{
    QuadroFarmPlan out;
    if (!profile.ok) {
        out.errors = profile.errors;
        if (out.errors.empty())
            out.errors.push_back({"PROFILE_OFFLINE", "Farm Mode has no printer calibration."});
        return out;
    }
    if (profile.mesh.matrix.empty()) {
        out.errors.push_back({"PROFILE_MESH_INVALID", "The saved bed mesh cannot be read."});
        return out;
    }
    if (footprint.empty()) {
        out.errors.push_back({"SLICE_EMPTY", "Farm Mode needs one model on the plate."});
        return out;
    }
    if (requested_count != 0 && (requested_count < 4 || requested_count % 4 != 0)) {
        out.errors.push_back({"PLAN_COUNT", "Farm Mode needs a multiple of 4 copies."});
        return out;
    }

    SliceModel model;
    model.bbox_extrude[0] = model.bbox_motion[0] = footprint.min_x;
    model.bbox_extrude[1] = model.bbox_motion[1] = footprint.min_y;
    model.bbox_extrude[2] = model.bbox_motion[2] = footprint.max_x;
    model.bbox_extrude[3] = model.bbox_motion[3] = footprint.max_y;
    model.printable_area = printable_area;
    model.config["filament_diameter"] = profile.extruders[0].filament_diameter > 0 ? profile.extruders[0].filament_diameter : 1.75;
    Block first;
    first.z = first_layer_z > 0 ? first_layer_z : 0.2;
    model.blocks.push_back(first);

    const double layer = layer_height > 0 ? layer_height : first.z;
    const double used_nozzle = nozzle > 0 ? nozzle : profile.extruders[0].nozzle_diameter;
    int layer_count = 0;
    if (model_height > 0 && layer > 0)
        layer_count = std::max(1, (int)std::ceil(model_height / layer - 1e-9));

    auto accept = [&](int count, QuadroFarmError* failure) -> bool {
        FarmPlan layout;
        Diags diags;
        if (!layout_slots(model, profile, count, layout, diags)) {
            if (failure)
                *failure = {"PLAN_DOES_NOT_FIT", "That many copies of this model do not fit on the measured bed."};
            return false;
        }
        const double head_delta = sample_head_delta(layout, model.bbox_extrude);
        std::string foundation_error;
        const int foundation = quadro_farm_foundation_layers(head_delta, layer, used_nozzle, layer_count, foundation_error);
        publish_plan(out, layout, model, count, foundation, head_delta, layer, used_nozzle, profile.fingerprint);
        out.from_engine = false;
        if (!foundation_error.empty()) {
            const char* code = foundation_error.find("layer height") != std::string::npos ? "PLAN_LAYER_HEIGHT"
                : (foundation_error.find("foundation needs") != std::string::npos ? "PLAN_FOUNDATION" : "PLAN_FOUNDATION_RANGE");
            if (failure)
                *failure = {code, foundation_error};
            out.errors.push_back({code, foundation_error});
            if (code == std::string("PLAN_FOUNDATION_RANGE"))
                out.foundation_fit_count = foundation_fit_copies(model, profile, layer, used_nozzle, layer_count);
            return false;
        }
        return true;
    };

    if (requested_count > 0) {
        QuadroFarmError failure;
        if (!accept(requested_count, &failure) && out.errors.empty())
            out.errors.push_back(failure);
        return out;
    }
    QuadroFarmError last_fit_failure;
    bool fitted = false;
    const auto started = std::chrono::steady_clock::now();
    const int start = estimate_model_copies(model, profile);
    const int layout_max = largest_fitting_count(start, [&](int count) {
        FarmPlan layout;
        Diags diags;
        return layout_slots(model, profile, count, layout, diags);
    });
    for (int count = layout_max; count >= 4; count -= 4) {
        QuadroFarmError failure;
        if (accept(count, &failure)) {
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
            BOOST_LOG_TRIVIAL(info) << "[FarmTiming] preview_plan search ms=" << ms << " start=" << start << " fit=" << count;
            return out;
        }
        if (failure.code != "PLAN_DOES_NOT_FIT") {
            fitted = true;
            last_fit_failure = failure;
            if (failure.code == "PLAN_LAYER_HEIGHT" || failure.code == "PLAN_FOUNDATION_RANGE" || failure.code == "PLAN_FOUNDATION")
                break;
        }
    }
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
    BOOST_LOG_TRIVIAL(info) << "[FarmTiming] preview_plan search ms=" << ms << " start=" << start << " fit=0";
    if (fitted)
        out.errors = {last_fit_failure};
    else
        out.errors.push_back({"PLAN_DOES_NOT_FIT", "That many copies of this model do not fit on the measured bed."});
    return out;
}

} // namespace Slic3r
