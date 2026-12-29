#include "QuadroFarm.hpp"
#include "QuadroCalibCache.hpp"

#include "GCode/GCodeProcessor.hpp"
#include "Model.hpp"
#include "PrintBase.hpp"
#include "PrintConfig.hpp"
#include "Utils.hpp"

#include <boost/filesystem.hpp>
#include <boost/log/trivial.hpp>
#include <boost/nowide/fstream.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <iomanip>
#include <map>
#include <mutex>
#include <sstream>
#include <vector>

namespace Slic3r {

std::string quadro_farm_sha256_hex(const std::string& data)
{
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

namespace {

std::mutex g_job_mutex;
QuadroFarmJob g_job;

std::string trim(std::string s)
{
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front())))
        s.erase(s.begin());
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back())))
        s.pop_back();
    return s;
}

std::string lower_copy(std::string s)
{
    for (char& c : s)
        c = (char)std::tolower(static_cast<unsigned char>(c));
    return s;
}

void add_error(std::vector<QuadroFarmError>& errors, const std::string& code, const std::string& message)
{
    errors.push_back(QuadroFarmError{code, message});
}

using SectionMap = std::map<std::string, std::map<std::string, std::string>>;

SectionMap parse_cfg(const std::string& text)
{
    SectionMap sections;
    std::string cur;
    std::string last_key;
    std::istringstream in(text);
    std::string raw;
    while (std::getline(in, raw)) {
        if (!raw.empty() && raw.back() == '\r')
            raw.pop_back();
        const std::string stripped = trim(raw);
        if (stripped.empty() || stripped[0] == '#' || stripped[0] == ';')
            continue;
        if (!raw.empty() && (raw[0] != ' ' && raw[0] != '\t') && stripped.front() == '[' && stripped.back() == ']') {
            cur = stripped.substr(1, stripped.size() - 2);
            sections[cur];
            last_key.clear();
            continue;
        }
        if (cur.empty())
            continue;
        if (!raw.empty() && (raw[0] == ' ' || raw[0] == '\t') && !last_key.empty()) {
            sections[cur][last_key] += "\n" + stripped;
            continue;
        }
        const auto sep = stripped.find_first_of(":=");
        if (sep == std::string::npos)
            continue;
        last_key = lower_copy(trim(stripped.substr(0, sep)));
        std::string val = trim(stripped.substr(sep + 1));
        const auto comment = val.find_first_of("#;");
        if (comment != std::string::npos)
            val = trim(val.substr(0, comment));
        sections[cur][last_key] = val;
    }
    return sections;
}

void split_save_config(const std::string& text, std::string& main, std::string& saved)
{
    std::ostringstream main_out, saved_out;
    bool in_saved = false;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.rfind("#*# <", 0) == 0 && line.find("SAVE_CONFIG") != std::string::npos) {
            in_saved = true;
            continue;
        }
        if (in_saved && line.rfind("#*#", 0) == 0) {
            std::string rest = line.size() > 3 ? line.substr(3) : "";
            if (!rest.empty() && rest[0] == ' ')
                rest.erase(rest.begin());
            saved_out << rest << "\n";
        } else if (!in_saved) {
            main_out << line << "\n";
        }
    }
    main = main_out.str();
    saved = saved_out.str();
}

bool parse_double(const std::string& text, double& out)
{
    if (text.empty())
        return false;
    char* end = nullptr;
    out = std::strtod(text.c_str(), &end);
    return end != text.c_str();
}

double field(const std::map<std::string, std::string>& sec, const std::string& key, double fallback, bool required,
             const std::string& where, std::vector<QuadroFarmError>& errors)
{
    auto it = sec.find(key);
    if (it == sec.end() || it->second.empty()) {
        if (required)
            add_error(errors, "PROFILE_MISSING_VALUE", where + ": missing " + key);
        return fallback;
    }
    double value = 0;
    if (!parse_double(it->second, value)) {
        add_error(errors, "PROFILE_BAD_VALUE", where + ": " + key + " is not a number");
        return fallback;
    }
    return value;
}

std::string basename_of(const std::string& path)
{
    const auto slash = path.find_last_of("/\\");
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

bool glob_match(const std::string& pattern, const std::string& name)
{
    size_t pi = 0, ni = 0, star = std::string::npos, mark = 0;
    while (ni < name.size()) {
        if (pi < pattern.size() && (pattern[pi] == '?' || pattern[pi] == name[ni])) {
            ++pi;
            ++ni;
        } else if (pi < pattern.size() && pattern[pi] == '*') {
            star = pi++;
            mark = ni;
        } else if (star != std::string::npos) {
            pi = star + 1;
            ni = ++mark;
        } else {
            return false;
        }
    }
    while (pi < pattern.size() && pattern[pi] == '*')
        ++pi;
    return pi == pattern.size();
}

std::string cache_file(const std::string& machine_id)
{
    std::string safe;
    for (unsigned char c : machine_id) {
        if (std::isalnum(c))
            safe.push_back((char)c);
        else
            safe.push_back('_');
    }
    if (safe.empty())
        safe = "machine";
    return (boost::filesystem::path(data_dir()) / "quadro_farm" / (safe + ".profile")).string();
}

void write_profile(std::ostream& out, const QuadroMachineProfile& profile)
{
    out << "machine " << profile.machine_id << "\n";
    out << "fetched " << profile.fetched_at << "\n";
    out << "mesh_name " << profile.mesh_name << "\n";
    out << "mesh " << profile.mesh.min_x << " " << profile.mesh.max_x << " " << profile.mesh.min_y << " " << profile.mesh.max_y
        << " " << profile.mesh.x_count << " " << profile.mesh.y_count << "\n";
    out << "mesh_interp " << profile.mesh.algo << " " << profile.mesh.tension << " " << profile.mesh.x_pps << " "
        << profile.mesh.y_pps << " " << profile.mesh.version << "\n";
    out << "fingerprint " << profile.fingerprint << "\n";
    out << "fade " << profile.fade_start << " " << profile.fade_end << "\n";
    for (int y = 0; y < profile.mesh.y_count; ++y) {
        out << "row";
        for (int x = 0; x < profile.mesh.x_count; ++x)
            out << " " << profile.mesh.points[y * profile.mesh.x_count + x];
        out << "\n";
    }
    for (int t = 0; t < 4; ++t) {
        const auto& o = profile.offsets[t];
        const auto& c = profile.carriages[t];
        const auto& e = profile.extruders[t];
        out << "offset " << t << " " << o.x << " " << o.y << " " << o.z << "\n";
        out << "carriage " << t << " " << c.position_min << " " << c.position_max << " " << c.position_endstop << "\n";
        out << "extruder " << t << " " << e.nozzle_diameter << " " << e.filament_diameter << " " << e.min_extrude_temp << " "
            << e.max_temp << " " << e.fan << "\n";
    }
    out << "axis y " << profile.carriage_y.position_min << " " << profile.carriage_y.position_max << "\n";
    out << "axis z " << profile.carriage_z.position_min << " " << profile.carriage_z.position_max << "\n";
    out << "limits " << profile.max_velocity << " " << profile.max_accel << " " << profile.max_z_velocity << " "
        << profile.min_clearance << " " << profile.bed_max_temp << "\n";
    out << "macros " << (profile.has_print_home ? 1 : 0) << " " << (profile.has_m109 ? 1 : 0) << " " << (profile.has_m190 ? 1 : 0) << "\n";
}

bool read_profile(std::istream& in, QuadroMachineProfile& profile)
{
    std::string tag;
    if (!(in >> tag) || tag != "machine")
        return false;
    std::getline(in, profile.machine_id);
    profile.machine_id = trim(profile.machine_id);
    std::string line;
    int rows_read = 0;
    bool have_interp = false;
    while (std::getline(in, line)) {
        line = trim(line);
        if (line.empty())
            continue;
        std::istringstream ls(line);
        ls >> tag;
        if (tag == "fetched") {
            std::getline(ls, profile.fetched_at);
            profile.fetched_at = trim(profile.fetched_at);
        } else if (tag == "mesh_name") {
            std::getline(ls, profile.mesh_name);
            profile.mesh_name = trim(profile.mesh_name);
            profile.mesh.name = profile.mesh_name;
        } else if (tag == "mesh_interp") {
            ls >> profile.mesh.algo >> profile.mesh.tension >> profile.mesh.x_pps >> profile.mesh.y_pps >> profile.mesh.version;
            have_interp = true;
        } else if (tag == "fingerprint") {
            ls >> profile.fingerprint;
        } else if (tag == "fade") {
            ls >> profile.fade_start >> profile.fade_end;
        } else if (tag == "mesh") {
            ls >> profile.mesh.min_x >> profile.mesh.max_x >> profile.mesh.min_y >> profile.mesh.max_y >> profile.mesh.x_count >>
                profile.mesh.y_count;
            profile.mesh.points.assign(std::max(0, profile.mesh.x_count * profile.mesh.y_count), 0);
        } else if (tag == "row") {
            if (profile.mesh.x_count > 0 && rows_read < profile.mesh.y_count) {
                for (int x = 0; x < profile.mesh.x_count; ++x)
                    ls >> profile.mesh.points[rows_read * profile.mesh.x_count + x];
                ++rows_read;
            }
        } else if (tag == "offset") {
            int t = 0;
            ls >> t;
            if (t >= 0 && t < 4)
                ls >> profile.offsets[t].x >> profile.offsets[t].y >> profile.offsets[t].z;
        } else if (tag == "carriage") {
            int t = 0;
            ls >> t;
            if (t >= 0 && t < 4)
                ls >> profile.carriages[t].position_min >> profile.carriages[t].position_max >> profile.carriages[t].position_endstop;
        } else if (tag == "extruder") {
            int t = 0;
            ls >> t;
            if (t >= 0 && t < 4) {
                ls >> profile.extruders[t].nozzle_diameter >> profile.extruders[t].filament_diameter >>
                    profile.extruders[t].min_extrude_temp >> profile.extruders[t].max_temp;
                std::getline(ls, profile.extruders[t].fan);
                profile.extruders[t].fan = trim(profile.extruders[t].fan);
            }
        } else if (tag == "axis") {
            std::string which;
            ls >> which;
            QuadroCarriage& axis = which == "z" ? profile.carriage_z : profile.carriage_y;
            ls >> axis.position_min >> axis.position_max;
        } else if (tag == "limits") {
            ls >> profile.max_velocity >> profile.max_accel >> profile.max_z_velocity >> profile.min_clearance >> profile.bed_max_temp;
        } else if (tag == "macros") {
            int home = 0, m109 = 0, m190 = 0;
            ls >> home >> m109 >> m190;
            profile.has_print_home = home != 0;
            profile.has_m109 = m109 != 0;
            profile.has_m190 = m190 != 0;
        }
    }
    if (!have_interp)
        return false;
    std::string mesh_error;
    if (!profile.mesh.build(mesh_error))
        return false;
    profile.ok = profile.errors.empty() && !profile.mesh.empty();
    profile.from_cache = true;
    return profile.ok;
}

struct GMove
{
    double x = 0, y = 0, z = 0, e = 0, f = 0;
    bool   has_xy = false;
    bool   extrude = false;
};

struct GLayer
{
    double z = 0;
    std::vector<GMove> moves;
};

bool parse_layers(const std::string& gcode, std::vector<GLayer>& layers, std::string& error)
{
    double x = 0, y = 0, z = 0, f = 0;
    bool layer_open = false;
    int object_names = 0;
    std::string last_object;
    std::istringstream in(gcode);
    std::string line;
    auto ensure_layer = [&](double layer_z) {
        if (!layer_open) {
            layers.push_back(GLayer{});
            layers.back().z = layer_z;
            layer_open = true;
        }
    };
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        const std::string stripped = trim(line);
        if (stripped.rfind(";", 0) == 0) {
            if (stripped.find("LAYER_CHANGE") != std::string::npos) {
                layer_open = false;
            } else if (stripped.rfind(";Z:", 0) == 0 || stripped.rfind("; Z:", 0) == 0) {
                double layer_z = z;
                parse_double(stripped.substr(stripped.find(':') + 1), layer_z);
                ensure_layer(layer_z);
                z = layer_z;
            } else if (stripped.rfind("; printing object ", 0) == 0) {
                // "; stop printing object" and "; start printing object" belong to the same copy.
                const std::string identity = stripped.substr(18);
                if (identity != last_object) {
                    ++object_names;
                    last_object = identity;
                }
            }
            continue;
        }
        if (stripped.rfind("G91", 0) == 0) {
            error = "The G-code contains a relative positioning command Farm Mode cannot reproduce.";
            return false;
        }
        if (stripped.rfind("T1", 0) == 0 || stripped.rfind("T2", 0) == 0 || stripped.rfind("T3", 0) == 0) {
            error = "The G-code uses more than one extruder. Farm Mode needs a single-colour model sliced for T0.";
            return false;
        }
        if (stripped.rfind("G0", 0) != 0 && stripped.rfind("G1", 0) != 0)
            continue;
        GMove mv;
        mv.x = x;
        mv.y = y;
        mv.z = z;
        mv.f = f;
        bool has_e = false;
        std::istringstream ws(stripped);
        std::string word;
        ws >> word;
        while (ws >> word) {
            if (word.empty())
                continue;
            const char axis = word[0];
            double value = 0;
            if (!parse_double(word.substr(1), value))
                continue;
            if (axis == 'X' || axis == 'x') {
                mv.x = value;
                mv.has_xy = true;
            } else if (axis == 'Y' || axis == 'y') {
                mv.y = value;
                mv.has_xy = true;
            } else if (axis == 'Z' || axis == 'z') {
                mv.z = value;
            } else if (axis == 'E' || axis == 'e') {
                mv.e = value;
                has_e = true;
            } else if (axis == 'F' || axis == 'f') {
                mv.f = value;
            }
        }
        x = mv.x;
        y = mv.y;
        z = mv.z;
        f = mv.f;
        mv.extrude = has_e && mv.e > 0;
        if (!mv.has_xy && !has_e && mv.z == z)
            continue;
        ensure_layer(z);
        layers.back().moves.push_back(mv);
    }
    if (object_names > 1) {
        error = "The G-code contains more than one object. Slice exactly one copy of one model.";
        return false;
    }
    layers.erase(std::remove_if(layers.begin(), layers.end(), [](const GLayer& layer) { return layer.moves.empty(); }), layers.end());
    if (layers.size() < 2) {
        error = "The G-code contains no printable layers.";
        return false;
    }
    return true;
}

std::string fmt_num(double value, int digits)
{
    std::ostringstream out;
    out.setf(std::ios::fixed);
    out.precision(digits);
    out << value;
    std::string text = out.str();
    if (text.find('.') != std::string::npos) {
        while (!text.empty() && text.back() == '0')
            text.pop_back();
        if (!text.empty() && text.back() == '.')
            text.pop_back();
    }
    if (text == "-0")
        text = "0";
    return text;
}

} // namespace

QuadroProductionMode quadro_mode_from_string(const std::string& mode)
{
    if (mode == "farm")
        return QuadroProductionMode::Farm;
    if (mode == "dual_color")
        return QuadroProductionMode::DualColor;
    if (mode == "copy")
        return QuadroProductionMode::Copy;
    if (mode == "mirror")
        return QuadroProductionMode::Mirror;
    return QuadroProductionMode::Normal;
}

const char* quadro_mode_to_string(QuadroProductionMode mode)
{
    switch (mode) {
    case QuadroProductionMode::Farm: return "farm";
    case QuadroProductionMode::DualColor: return "dual_color";
    case QuadroProductionMode::Copy: return "copy";
    case QuadroProductionMode::Mirror: return "mirror";
    case QuadroProductionMode::Normal: break;
    }
    return "normal";
}

// Marks the titles for translation extraction and keeps the raw English.
#define L(s) (s)
const char* quadro_mode_title(QuadroProductionMode mode)
{
    switch (mode) {
    case QuadroProductionMode::Farm: return L("Farm Mode");
    case QuadroProductionMode::Copy: return L("Copy Mode");
    case QuadroProductionMode::Mirror: return L("Mirror Mode");
    case QuadroProductionMode::DualColor:
    case QuadroProductionMode::Normal: break;
    }
    return "";
}
#undef L

bool quadro_mode_ready(QuadroProductionMode mode)
{
    return mode == QuadroProductionMode::Normal || mode == QuadroProductionMode::Farm ||
           mode == QuadroProductionMode::Copy || mode == QuadroProductionMode::Mirror;
}

// QuadroBedMesh::build and z live in QuadroFarmEngine.cpp.

std::vector<QuadroFarmError> quadro_farm_input_errors(int object_count, int instance_count, bool painted)
{
    std::vector<QuadroFarmError> errors;
    if (object_count < 1)
        add_error(errors, "SLICE_EMPTY", "Farm Mode needs at least one model on the plate.");
    (void)instance_count;
    if (painted) {
        add_error(errors, "SLICE_UNSUPPORTED_TOOL",
                  "The model uses more than one colour. Farm Mode needs a single-colour model.");
    }
    return errors;
}

QuadroMachineProfile quadro_parse_config_files(const std::map<std::string, std::string>& files, const std::string& mesh_name)
{
    QuadroMachineProfile profile;
    std::vector<std::string> printer_cfgs;
    for (const auto& [name, text] : files) {
        (void)text;
        if (lower_copy(basename_of(name)) == "printer.cfg")
            printer_cfgs.push_back(name);
    }
    if (printer_cfgs.size() != 1) {
        add_error(profile.errors, "PROFILE_PRINTER_CFG", "The printer config must contain exactly one printer.cfg.");
        return profile;
    }

    std::string main_text, saved_text;
    split_save_config(files.at(printer_cfgs.front()), main_text, saved_text);
    SectionMap sections = parse_cfg(main_text);
    profile.source_files = files;

    const std::string base = printer_cfgs.front().find('/') == std::string::npos ? std::string() :
        printer_cfgs.front().substr(0, printer_cfgs.front().find_last_of('/'));
    std::vector<std::string> includes;
    for (const auto& [name, body] : sections) {
        if (name.rfind("include ", 0) == 0)
            includes.push_back(trim(name.substr(8)));
        if (name.rfind("gcode_macro ", 0) == 0) {
            const std::string macro = lower_copy(trim(name.substr(12)));
            if (macro == "_print_home")
                profile.has_print_home = true;
            if (macro == "m109")
                profile.has_m109 = true;
            if (macro == "m190")
                profile.has_m190 = true;
        }
        (void)body;
    }
    for (const std::string& include : includes) {
        // Studio leaves glob includes unexpanded and only warns.
        if (include.find_first_of("*?[") != std::string::npos)
            continue;
        bool found = false;
        for (const auto& [name, text] : files) {
            const std::string file_name = basename_of(name);
            if (name == include || file_name == include || (!base.empty() && name == base + "/" + include)) {
                found = true;
                const SectionMap extra = parse_cfg(text);
                for (const auto& [sec, body] : extra) {
                    if (sec.rfind("gcode_macro ", 0) == 0) {
                        const std::string macro = lower_copy(trim(sec.substr(12)));
                        if (macro == "_print_home")
                            profile.has_print_home = true;
                        if (macro == "m109")
                            profile.has_m109 = true;
                        if (macro == "m190")
                            profile.has_m190 = true;
                    }
                    for (const auto& [key, value] : body)
                        sections[sec][key] = value;
                }
            }
        }
        if (!found)
            add_error(profile.errors, "PROFILE_INCLUDE_MISSING", "printer.cfg includes " + include + " which was not found.");
    }
    const SectionMap saved = parse_cfg(saved_text);
    for (const auto& [name, body] : saved) {
        for (const auto& [key, value] : body)
            sections[name][key] = value;
        if (name.rfind("gcode_macro ", 0) == 0) {
            const std::string macro = lower_copy(trim(name.substr(12)));
            if (macro == "_print_home")
                profile.has_print_home = true;
            if (macro == "m109")
                profile.has_m109 = true;
            if (macro == "m190")
                profile.has_m190 = true;
        }
    }

    const char* required[] = {
        "printer", "quadro_parallel_carriage", "carriage carriage_y", "carriage carriage_z", "heater_bed",
        "carriage carriage_t0", "dual_carriage carriage_t1", "dual_carriage carriage_t2", "dual_carriage carriage_t3",
        "extruder", "extruder1", "extruder2", "extruder3"
    };
    for (const char* name : required) {
        if (!sections.count(name))
            add_error(profile.errors, "PROFILE_SECTION_MISSING", std::string("Profile lacks [") + name + "].");
    }
    if (!profile.errors.empty())
        return profile;

    const auto& printer = sections["printer"];
    const std::string kinematics = printer.count("kinematics") ? printer.at("kinematics") : "";
    if (kinematics != "cartesian" && kinematics != "generic_cartesian")
        add_error(profile.errors, "PROFILE_KINEMATICS", "Unsupported kinematics.");
    profile.max_velocity = field(printer, "max_velocity", 0, true, "printer", profile.errors);
    profile.max_accel = field(printer, "max_accel", 0, true, "printer", profile.errors);
    profile.max_z_velocity = field(printer, "max_z_velocity", 5, false, "printer", profile.errors);
    if (sections.count("bed_mesh")) {
        profile.fade_start = field(sections["bed_mesh"], "fade_start", 1, false, "bed_mesh", profile.errors);
        profile.fade_end = field(sections["bed_mesh"], "fade_end", 0, false, "bed_mesh", profile.errors);
    }
    profile.min_clearance = field(sections["quadro_parallel_carriage"], "min_clearance", 56.25, false, "quadro_parallel_carriage", profile.errors);
    profile.bed_max_temp = field(sections["heater_bed"], "max_temp", 0, true, "heater_bed", profile.errors);

    const char* carriage_names[] = {"carriage carriage_t0", "dual_carriage carriage_t1", "dual_carriage carriage_t2", "dual_carriage carriage_t3"};
    const char* extruder_names[] = {"extruder", "extruder1", "extruder2", "extruder3"};
    for (int t = 0; t < 4; ++t) {
        const auto& carriage = sections[carriage_names[t]];
        profile.carriages[t].position_min = field(carriage, "position_min", 0, true, carriage_names[t], profile.errors);
        profile.carriages[t].position_max = field(carriage, "position_max", 0, true, carriage_names[t], profile.errors);
        profile.carriages[t].position_endstop = field(carriage, "position_endstop", 0, true, carriage_names[t], profile.errors);
        const std::string fan = "fan_generic fan_t" + std::to_string(t);
        if (!sections.count(fan))
            add_error(profile.errors, "PROFILE_FAN_MISSING", "Part cooling fan [" + fan + "] was not found.");
        const auto& extruder = sections[extruder_names[t]];
        profile.extruders[t].nozzle_diameter = field(extruder, "nozzle_diameter", 0.4, true, extruder_names[t], profile.errors);
        profile.extruders[t].filament_diameter = field(extruder, "filament_diameter", 1.75, true, extruder_names[t], profile.errors);
        profile.extruders[t].min_extrude_temp = field(extruder, "min_extrude_temp", 170, false, extruder_names[t], profile.errors);
        profile.extruders[t].max_temp = field(extruder, "max_temp", 300, true, extruder_names[t], profile.errors);
        profile.extruders[t].rotation_distance = field(extruder, "rotation_distance", 0, true, extruder_names[t], profile.errors);
        profile.extruders[t].max_extrude_only_distance = field(extruder, "max_extrude_only_distance", 50, false, extruder_names[t], profile.errors);
        profile.extruders[t].fan = "fan_t" + std::to_string(t);
    }
    profile.carriage_y.position_min = field(sections["carriage carriage_y"], "position_min", 0, true, "carriage_y", profile.errors);
    profile.carriage_y.position_max = field(sections["carriage carriage_y"], "position_max", 0, true, "carriage_y", profile.errors);
    profile.carriage_z.position_min = field(sections["carriage carriage_z"], "position_min", 0, true, "carriage_z", profile.errors);
    profile.carriage_z.position_max = field(sections["carriage carriage_z"], "position_max", 0, true, "carriage_z", profile.errors);

    for (const auto& [name, body] : sections) {
        if (name.rfind("bed_mesh ", 0) == 0)
            profile.mesh_names.push_back(trim(name.substr(9)));
        (void)body;
    }
    std::string chosen = mesh_name;
    if (profile.mesh_names.empty()) {
        add_error(profile.errors, "PROFILE_MESH_MISSING", "The printer profile has no saved bed mesh.");
    } else if (chosen.empty()) {
        if (profile.mesh_names.size() == 1)
            chosen = profile.mesh_names.front();
        else
            add_error(profile.errors, "PROFILE_MESH_AMBIGUOUS", "Several saved bed meshes were found.");
    } else if (std::find(profile.mesh_names.begin(), profile.mesh_names.end(), chosen) == profile.mesh_names.end()) {
        add_error(profile.errors, "PROFILE_MESH_MISSING", "The requested bed mesh was not found.");
    }
    if (!chosen.empty() && sections.count("bed_mesh " + chosen)) {
        const auto& mesh = sections["bed_mesh " + chosen];
        profile.mesh.name = chosen;
        profile.mesh_name = chosen;
        profile.mesh.min_x = field(mesh, "min_x", 0, true, "bed_mesh", profile.errors);
        profile.mesh.max_x = field(mesh, "max_x", 0, true, "bed_mesh", profile.errors);
        profile.mesh.min_y = field(mesh, "min_y", 0, true, "bed_mesh", profile.errors);
        profile.mesh.max_y = field(mesh, "max_y", 0, true, "bed_mesh", profile.errors);
        profile.mesh.x_count = (int)field(mesh, "x_count", 0, true, "bed_mesh", profile.errors);
        profile.mesh.y_count = (int)field(mesh, "y_count", 0, true, "bed_mesh", profile.errors);
        profile.mesh.x_pps = (int)field(mesh, "mesh_x_pps", 2, false, "bed_mesh", profile.errors);
        profile.mesh.y_pps = (int)field(mesh, "mesh_y_pps", 2, false, "bed_mesh", profile.errors);
        profile.mesh.algo = mesh.count("algo") ? mesh.at("algo") : "lagrange";
        profile.mesh.tension = field(mesh, "tension", 0.2, false, "bed_mesh", profile.errors);
        profile.mesh.version = (int)field(mesh, "version", 1, false, "bed_mesh", profile.errors);
        if (profile.mesh.version != 1)
            add_error(profile.errors, "PROFILE_MESH_VERSION", "Unsupported saved mesh version.");
        if (mesh.count("points")) {
            std::istringstream rows(mesh.at("points"));
            std::string row;
            while (std::getline(rows, row)) {
                std::replace(row.begin(), row.end(), ',', ' ');
                std::istringstream cols(row);
                double sample = 0;
                while (cols >> sample)
                    profile.mesh.points.push_back(sample);
            }
        }
        if (profile.mesh.empty())
            add_error(profile.errors, "PROFILE_MESH_INVALID", "The saved bed mesh cannot be read.");
        else {
            std::string mesh_error;
            if (!profile.mesh.build(mesh_error))
                add_error(profile.errors, "PROFILE_MESH_INVALID", mesh_error);
        }
    }

    std::string offsets_name;
    for (const auto& [name, text] : files) {
        (void)text;
        if (lower_copy(basename_of(name)) == "bed_pin_offsets.json") {
            if (!offsets_name.empty())
                add_error(profile.errors, "PROFILE_OFFSETS_AMBIGUOUS", "More than one bed_pin_offsets.json was found.");
            offsets_name = name;
        }
    }
    if (offsets_name.empty()) {
        add_error(profile.errors, "PROFILE_OFFSETS_MISSING", "The printer profile has no tool offset file (bed_pin_offsets.json).");
    } else {
        try {
            const auto json = nlohmann::json::parse(files.at(offsets_name));
            for (int t = 0; t < 4; ++t) {
                const auto& item = json.at("T" + std::to_string(t));
                profile.offsets[t].x = item.at("x").get<double>();
                profile.offsets[t].y = item.at("y").get<double>();
                profile.offsets[t].z = item.at("z").get<double>();
            }
            if (std::abs(profile.offsets[0].x) > 1e-9 || std::abs(profile.offsets[0].y) > 1e-9 || std::abs(profile.offsets[0].z) > 1e-9)
                add_error(profile.errors, "PROFILE_OFFSETS_REFERENCE", "T0 offset must be the zero reference.");
            for (int t = 0; t < 4; ++t) {
                if (std::abs(profile.offsets[t].x) > 5 || std::abs(profile.offsets[t].y) > 5 || std::abs(profile.offsets[t].z) > 2)
                    add_error(profile.errors, "PROFILE_OFFSETS_IMPLAUSIBLE", "A tool offset is outside the calibration range.");
            }
        } catch (...) {
            add_error(profile.errors, "PROFILE_OFFSETS_INVALID", "bed_pin_offsets.json is malformed.");
        }
    }
    if (!profile.has_print_home || !profile.has_m109 || !profile.has_m190)
        add_error(profile.errors, "PROFILE_MACRO_MISSING", "A required printer macro is missing (_PRINT_HOME, M109 or M190).");
    if (profile.fade_end > profile.fade_start && !profile.mesh.points.empty()) {
        double lo = profile.mesh.points.front(), hi = lo;
        for (double v : profile.mesh.points) {
            lo = std::min(lo, v);
            hi = std::max(hi, v);
        }
        if (std::max(std::abs(lo), std::abs(hi)) >= profile.fade_end - profile.fade_start)
            add_error(profile.errors, "MESH_FADE_RANGE", "mesh range exceeds fade distance");
    }

    // Studio fingerprint: sha256 of sorted relative names plus raw file bytes, first 16 hex chars.
    {
        std::vector<std::string> names;
        for (const auto& [name, text] : files) {
            (void)text;
            names.push_back(name);
        }
        std::sort(names.begin(), names.end());
        std::string joined;
        for (const std::string& name : names) {
            joined += name;
            joined += files.at(name);
        }
        profile.fingerprint = quadro_farm_sha256_hex(joined).substr(0, 16);
    }

    profile.ok = profile.errors.empty();
    return profile;
}

QuadroFarmPlan quadro_plan_farm(const QuadroMachineProfile& profile, const QuadroModelFootprint& model, int requested_count)
{
    QuadroFarmPlan plan;
    const double min_gap = 2.0;
    const double head_margin = 5.0;
    plan.min_gap = min_gap;
    if (!profile.ok) {
        if (!profile.errors.empty())
            plan.errors = profile.errors;
        else
            add_error(plan.errors, "PROFILE_MESH_MISSING", "The printer profile has no saved bed mesh.");
        return plan;
    }
    if (model.empty()) {
        add_error(plan.errors, "SLICE_EMPTY", "Farm Mode needs one model on the plate.");
        return plan;
    }
    if (requested_count != 0 && (requested_count < 4 || requested_count % 4 != 0)) {
        add_error(plan.errors, "PLAN_COUNT", "Farm Mode needs a multiple of 4 copies.");
        return plan;
    }

    const double width = model.width();
    const double height = model.height();
    const double bed_x0 = std::max(profile.mesh.min_x, profile.carriages[0].position_min);
    const double bed_x1 = std::min(profile.mesh.max_x, profile.carriages[3].position_max);
    const double bed_y0 = std::max({profile.mesh.min_y, profile.carriage_y.position_min, 12.0});
    const double bed_y1 = std::min(profile.mesh.max_y, profile.carriage_y.position_max);
    if (bed_x1 - bed_x0 < width || bed_y1 - bed_y0 < height) {
        add_error(plan.errors, "PLAN_PURGE_LANES", "There is not enough room on the measured bed for this model and the prime lines.");
        return plan;
    }

    auto try_count = [&](int count) -> QuadroFarmPlan {
        QuadroFarmPlan candidate;
        candidate.count = count;
        candidate.min_gap = min_gap;
        const int groups = count / 4;
        const double need_sync = profile.min_clearance + head_margin;
        bool placed = false;
        double sync = 0, col_pitch = 0, row_pitch = 0, center_x = 0, center_y = 0;
        int cols = 1;
        for (double gap = 5.0; gap >= min_gap - 1e-9 && !placed; gap -= 0.25) {
            for (int try_cols = 1; try_cols <= groups && !placed; ++try_cols) {
                const int rows = (groups + try_cols - 1) / try_cols;
                const double cp = width + gap;
                const double rp = height + gap;
                const double try_sync = std::max(need_sync, (try_cols - 1) * cp + width + gap);
                const double span_x = 3 * try_sync + (try_cols - 1) * cp + width;
                const double span_y = (rows - 1) * rp + height;
                if (span_x <= (bed_x1 - bed_x0) + 1e-9 && span_y <= (bed_y1 - bed_y0) + 1e-9) {
                    placed = true;
                    cols = try_cols;
                    sync = try_sync;
                    col_pitch = cp;
                    row_pitch = rp;
                    center_x = 0.5 * (bed_x0 + bed_x1);
                    center_y = 0.5 * (bed_y0 + bed_y1);
                }
            }
        }
        if (!placed) {
            add_error(candidate.errors, "PLAN_DOES_NOT_FIT", "That many copies of this model do not fit on the measured bed.");
            return candidate;
        }
        if (sync < profile.min_clearance) {
            add_error(candidate.errors, "PLAN_COPY_CLEARANCE", "The four heads would be too close to each other while printing together.");
            return candidate;
        }
        candidate.sync_pitch = sync;
        const int rows = (groups + cols - 1) / cols;
        const double span_x = 3 * sync + (cols - 1) * col_pitch + width;
        const double span_y = (rows - 1) * row_pitch + height;
        const double x0 = center_x - span_x / 2.0;
        const double y0 = center_y - span_y / 2.0;
        const double model_cx = 0.5 * (model.min_x + model.max_x);
        const double model_cy = 0.5 * (model.min_y + model.max_y);
        int index = 0;
        for (int row = 0; row < rows; ++row) {
            for (int col = 0; col < cols && index < groups; ++col, ++index) {
                const double cx = x0 + col * col_pitch + (model_cx - model.min_x);
                const double cy = y0 + row * row_pitch + (model_cy - model.min_y);
                (void)cx;
                (void)cy;
                const double group_x = x0 + col * col_pitch;
                const double group_y = y0 + row * row_pitch;
                for (int tool = 0; tool < 4; ++tool) {
                    QuadroFarmSlot slot;
                    slot.index = index * 4 + tool;
                    slot.tool = tool;
                    slot.x0 = group_x + tool * sync;
                    slot.y0 = group_y;
                    slot.x1 = slot.x0 + width;
                    slot.y1 = slot.y0 + height;
                    if (slot.x0 < bed_x0 - 1e-6 || slot.x1 > bed_x1 + 1e-6 || slot.y0 < bed_y0 - 1e-6 || slot.y1 > bed_y1 + 1e-6)
                        add_error(candidate.errors, "PLAN_BED_BOUNDS", "Some copies would extend beyond the printable area.");
                    candidate.slots.push_back(slot);
                }
            }
        }
        for (size_t i = 0; i < candidate.slots.size() && candidate.errors.empty(); ++i) {
            for (size_t j = i + 1; j < candidate.slots.size(); ++j) {
                const auto& a = candidate.slots[i];
                const auto& b = candidate.slots[j];
                const double dx = std::max(0.0, std::max(a.x0, b.x0) - std::min(a.x1, b.x1) > 0
                    ? std::max(a.x0, b.x0) - std::min(a.x1, b.x1) : 0);
                const double gap_x = a.x1 <= b.x0 ? b.x0 - a.x1 : (b.x1 <= a.x0 ? a.x0 - b.x1 : -1);
                const double gap_y = a.y1 <= b.y0 ? b.y0 - a.y1 : (b.y1 <= a.y0 ? a.y0 - b.y1 : -1);
                const bool separated = gap_x >= min_gap - 1e-6 || gap_y >= min_gap - 1e-6 || (gap_x >= 0 && gap_y >= 0);
                if (!separated || (gap_x >= 0 && gap_y < 0 && gap_x < min_gap - 1e-6) || (gap_y >= 0 && gap_x < 0 && gap_y < min_gap - 1e-6)) {
                    if (gap_x < min_gap && gap_y < min_gap) {
                        add_error(candidate.errors, "PLAN_COPY_GAP", "Copies would be closer together than the minimum gap.");
                        break;
                    }
                }
                (void)dx;
            }
        }
        return candidate;
    };

    if (requested_count > 0)
        return try_count(requested_count);

    const auto started = std::chrono::steady_clock::now();
    const int start = quadro_farm_estimate_copy_count(bed_x1 - bed_x0, bed_y1 - bed_y0, width, height, min_gap);
    int best_count = 0;
    QuadroFarmPlan best;
    auto consider = [&](int count) {
        QuadroFarmPlan candidate = try_count(count);
        if (candidate.ok()) {
            best_count = count;
            best = std::move(candidate);
            return true;
        }
        best = std::move(candidate);
        return false;
    };
    if (consider(start)) {
        for (int count = start + 4; count <= k_quadro_farm_count_cap; count += 4) {
            if (!consider(count))
                break;
        }
    } else {
        int lo = 1;
        int hi = start / 4 - 1;
        while (lo <= hi) {
            const int mid = (lo + hi) / 2;
            if (consider(mid * 4))
                lo = mid + 1;
            else
                hi = mid - 1;
        }
    }
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
    BOOST_LOG_TRIVIAL(info) << "[FarmTiming] quadro_plan_farm search ms=" << ms << " start=" << start << " fit=" << best_count;
    if (best_count >= 4)
        return try_count(best_count);
    if (best.errors.empty())
        add_error(best.errors, "PLAN_DOES_NOT_FIT", "That many copies of this model do not fit on the measured bed.");
    return best;
}

int quadro_farm_estimate_copy_count(double bed_width, double bed_height, double unit_width, double unit_height, double min_gap)
{
    const double cell_w = std::max(0.0, unit_width) + std::max(0.0, min_gap);
    const double cell_h = std::max(0.0, unit_height) + std::max(0.0, min_gap);
    int copies = 4;
    if (cell_w > 0.0 && cell_h > 0.0 && bed_width > 0.0 && bed_height > 0.0) {
        const double cells = (bed_width / cell_w) * (bed_height / cell_h);
        copies = (int)std::floor(cells + 1e-9);
    }
    copies = std::min(copies, k_quadro_farm_count_cap);
    copies = (copies / 4) * 4;
    return std::max(4, copies);
}

std::string quadro_farm_format_mm(double mm)
{
    char text[32];
    std::snprintf(text, sizeof(text), "%.2f", mm);
    return text;
}

void quadro_farm_set_job(const QuadroFarmJob& job)
{
    std::lock_guard<std::mutex> lock(g_job_mutex);
    g_job = job;
}

QuadroFarmJob quadro_farm_get_job()
{
    std::lock_guard<std::mutex> lock(g_job_mutex);
    return g_job;
}

bool load_legacy_profile(const std::string& machine_id, QuadroMachineProfile& out)
{
    boost::nowide::ifstream in(cache_file(machine_id));
    if (!in)
        return false;
    QuadroMachineProfile profile;
    if (!read_profile(in, profile))
        return false;
    profile.machine_id = machine_id;
    profile.from_cache = true;
    out = std::move(profile);
    return true;
}

void quadro_calib_migrate_legacy(const std::string& dev_id)
{
    if (dev_id.empty())
        return;
    QuadroCalibRecord existing;
    if (quadro_calib_cache_load(dev_id, existing))
        return;
    QuadroMachineProfile profile;
    if (!load_legacy_profile(dev_id, profile))
        return;
    QuadroCalibRecord record;
    record.dev_id      = dev_id;
    record.fetched_at  = profile.fetched_at;
    record.fingerprint = profile.fingerprint;
    record.mesh_name   = profile.mesh_name;
    record.files       = profile.source_files;
    quadro_calib_cache_store(record);
}

bool quadro_farm_cache_load(const std::string& machine_id, QuadroMachineProfile& out)
{
    quadro_calib_migrate_legacy(machine_id);
    QuadroCalibRecord record;
    if (quadro_calib_cache_load(machine_id, record) && !record.files.empty()) {
        QuadroMachineProfile profile = quadro_parse_config_files(record.files, record.mesh_name);
        profile.machine_id = machine_id;
        profile.fetched_at = record.fetched_at;
        profile.from_cache = true;
        if (!record.fingerprint.empty())
            profile.fingerprint = record.fingerprint;
        if (profile.ok) {
            out = std::move(profile);
            return true;
        }
    }
    return load_legacy_profile(machine_id, out);
}

void quadro_farm_cache_store(const QuadroMachineProfile& profile)
{
    if (profile.machine_id.empty() || profile.fingerprint == k_quadro_estimated_fingerprint)
        return;
    QuadroCalibRecord record;
    if (!quadro_calib_cache_load(profile.machine_id, record))
        record = {};
    record.dev_id      = profile.machine_id;
    record.fetched_at  = profile.fetched_at;
    record.fingerprint = profile.fingerprint;
    record.mesh_name   = profile.mesh_name;
    if (!profile.source_files.empty()) {
        record.files = profile.source_files;
        const std::vector<std::string> tracked = quadro_calib_tracked_names(record.files);
        for (auto it = record.files.begin(); it != record.files.end();) {
            if (std::find(tracked.begin(), tracked.end(), it->first) == tracked.end())
                it = record.files.erase(it);
            else
                ++it;
        }
        record.stamps = quadro_calib_filter_stamps(record.stamps, tracked);
    }
    quadro_calib_cache_store(record);
}

bool g_keep_farm_input = false;

void quadro_farm_set_keep_input(bool keep)
{
    g_keep_farm_input = keep;
}

// Copy the slicer identity line and every thumbnail block from the normal slice.
// Farm output replaces that file, and Moonraker reads these comments for the preview image.
// Duration, filament and layer-count lines stay behind: they describe the single-copy slice.
static std::string farm_slice_preview_header(const std::string& path)
{
    boost::nowide::ifstream in(path, std::ios::binary);
    if (!in)
        return {};

    std::string generated;
    std::string thumbs;
    bool in_thumb = false;
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (generated.empty() && (line.rfind("; generated by ", 0) == 0 || line.rfind(";generated by ", 0) == 0))
            generated = line;
        if (!in_thumb && line == "; THUMBNAIL_BLOCK_START")
            in_thumb = true;
        if (in_thumb) {
            thumbs += line;
            thumbs += '\n';
            if (line == "; THUMBNAIL_BLOCK_END")
                in_thumb = false;
            continue;
        }
        // Keep the blank line the slicer writes after each thumbnail block.
        if (!thumbs.empty() && line.empty() && (thumbs.size() < 2 || thumbs[thumbs.size() - 2] != '\n'))
            thumbs += '\n';
    }
    if (thumbs.empty())
        return {};

    std::string header;
    if (!generated.empty()) {
        header += generated;
        header += "\n\n";
    }
    header += thumbs;
    if (header.size() < 2 || header.compare(header.size() - 2, 2, "\n\n") != 0)
        header += '\n';
    return header;
}

bool quadro_rewrite_farm_file(const std::string& path, const std::string& mode, int requested_count, std::string& error,
                              const QuadroFarmRewriteControl* control)
{
    const auto started = std::chrono::steady_clock::now();
    struct Timing {
        std::chrono::steady_clock::time_point started;
        ~Timing()
        {
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
            BOOST_LOG_TRIVIAL(info) << "[FarmTiming] quadro_rewrite_farm_file ms=" << ms;
        }
    } timing{started};
    auto check_cancel = [&]() {
        if (control && control->cancel)
            control->cancel();
    };
    auto report = [&](int percent, const std::string& message) {
        if (control && control->status)
            control->status(percent, message);
    };
    auto drop_partial = [&]() {
        boost::system::error_code ignored;
        boost::filesystem::remove(path + ".partial", ignored);
    };
    if (mode != "farm")
        return true;
    try {
        check_cancel();
        report(82, "Farm: planning");
        QuadroFarmJob job = quadro_farm_get_job();
        if (!job.profile.ok) {
            error.clear();
            for (const QuadroFarmError& item : job.profile.errors) {
                if (!error.empty())
                    error += "\n";
                error += item.message;
            }
            if (error.empty())
                error = "Farm Mode has no printer calibration.";
            job.slice_error = error;
            quadro_farm_set_job(job);
            return false;
        }
        if (job.profile.mesh.matrix.empty()) {
            std::string mesh_error;
            if (!job.profile.mesh.build(mesh_error)) {
                error = mesh_error;
                job.slice_error = error;
                quadro_farm_set_job(job);
                return false;
            }
        }
        if (g_keep_farm_input) {
            boost::nowide::ifstream src(path, std::ios::binary);
            boost::nowide::ofstream dst(path + ".farm-input.gcode", std::ios::binary | std::ios::trunc);
            dst << src.rdbuf();
        }
        check_cancel();
        std::string gcode;
        QuadroFarmPlan plan;
        if (!quadro_farm_generate_gcode(path, job.profile, requested_count, gcode, error, &plan)) {
            job.slice_error = error;
            quadro_farm_set_job(job);
            return false;
        }
        check_cancel();
        const std::string preview_header = farm_slice_preview_header(path);
        const std::string partial = path + ".partial";
        {
            boost::nowide::ofstream output(partial, std::ios::binary | std::ios::trunc);
            if (!output) {
                error = "Farm Mode could not write the G-code.";
                job.slice_error = error;
                quadro_farm_set_job(job);
                return false;
            }
            if (!preview_header.empty())
                output.write(preview_header.data(), static_cast<std::streamsize>(preview_header.size()));
            const size_t chunk = 256 * 1024;
            for (size_t offset = 0; offset < gcode.size(); offset += chunk) {
                check_cancel();
                const size_t count = std::min(chunk, gcode.size() - offset);
                output.write(gcode.data() + offset, static_cast<std::streamsize>(count));
                const int percent = gcode.empty() ? 100 : int(100.0 * double(offset + count) / double(gcode.size()));
                report(84 + percent / 10, "Farm: writing G-code (" + std::to_string(percent) + "%)");
            }
        }
        check_cancel();
        boost::system::error_code rename_error;
        boost::filesystem::remove(path, rename_error);
        rename_error.clear();
        boost::filesystem::rename(partial, path, rename_error);
        if (rename_error) {
            drop_partial();
            error = "Farm Mode could not replace the G-code file.";
            job.slice_error = error;
            quadro_farm_set_job(job);
            return false;
        }
        job.plan = plan;
        job.slice_error.clear();
        quadro_farm_set_job(job);
        return true;
    } catch (const CanceledException&) {
        drop_partial();
        boost::system::error_code ignored;
        boost::filesystem::remove(path, ignored);
        throw;
    }
}

namespace {

bool farm_word_value(const std::string& line, char key, double& value)
{
    for (size_t i = 0; i < line.size(); ++i) {
        if (line[i] != key && line[i] != char(key + 32))
            continue;
        if (i > 0 && line[i - 1] != ' ' && line[i - 1] != '\t')
            continue;
        value = std::atof(line.c_str() + i + 1);
        return true;
    }
    return false;
}

int farm_extruder_tool(const std::string& line)
{
    const size_t at = line.find("EXTRUDER=");
    if (at == std::string::npos)
        return -1;
    const std::string name = line.substr(at + 9);
    if (name == "extruder" || name.rfind("extruder ", 0) == 0)
        return 0;
    if (name.rfind("extruder", 0) != 0 || name.size() < 9)
        return -1;
    const int tool = std::atoi(name.c_str() + 8);
    return (tool >= 0 && tool <= 3) ? tool : -1;
}

std::vector<int> farm_part_tools(const std::string& line)
{
    std::vector<int> tools;
    const size_t at = line.find("tools=");
    if (at == std::string::npos)
        return tools;
    size_t i = at + 6;
    while (i < line.size() && (std::isdigit(static_cast<unsigned char>(line[i])) || line[i] == ',')) {
        if (std::isdigit(static_cast<unsigned char>(line[i]))) {
            const int tool = line[i] - '0';
            if (tool >= 0 && tool <= 3)
                tools.push_back(tool);
        }
        ++i;
    }
    return tools;
}

double farm_named_number(const std::string& line, const std::string& key, double fallback)
{
    const size_t at = line.find(key);
    if (at == std::string::npos)
        return fallback;
    return std::atof(line.c_str() + at + key.size());
}

} // namespace

bool quadro_farm_apply_gcode_estimate(const std::string& path, const PrintConfig& config,
                                      const QuadroMachineProfile& profile, GCodeProcessorResult& result)
{
    boost::nowide::ifstream in(path);
    if (!in)
        return false;

    std::array<double, 4> filament_mm{};
    std::array<double, 4> head_x{};
    std::array<char, 4> head_known{};
    for (int t = 0; t < 4; ++t) {
        head_x[t] = profile.carriages[t].position_endstop;
        head_known[t] = 1;
    }

    bool relative_e = false;
    int tool = 0;
    std::vector<int> active_tools{0};
    double e_position = 0;
    double parallel_time = 0;
    int tool_changes = 0;
    int last_tool = -1;
    std::string timed;
    timed += "G90\nM83\nT0\n";

    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.rfind("M83", 0) == 0) {
            relative_e = true;
            timed += "M83\n";
            continue;
        }
        if (line.rfind("M82", 0) == 0) {
            relative_e = false;
            timed += "M82\n";
            continue;
        }
        if (line.rfind("G90", 0) == 0 || line.rfind("G91", 0) == 0 || line.rfind("M400", 0) == 0 ||
            line.rfind("SET_VELOCITY_LIMIT", 0) == 0) {
            timed += line;
            timed += '\n';
            continue;
        }
        if (line.rfind("ACTIVATE_EXTRUDER", 0) == 0) {
            const int next = farm_extruder_tool(line);
            if (next >= 0) {
                if (last_tool >= 0 && next != last_tool)
                    ++tool_changes;
                last_tool = next;
                tool = next;
                active_tools = {next};
                timed += "T" + std::to_string(next) + "\n";
            }
            continue;
        }
        if (line.rfind("; FARM_PART ", 0) == 0) {
            std::vector<int> tools = farm_part_tools(line);
            if (!tools.empty()) {
                active_tools = tools;
                tool = tools.front();
                timed += "T" + std::to_string(tool) + "\n";
            }
            continue;
        }
        if (line.rfind("QUADRO_PARALLEL_MOVE", 0) == 0) {
            const double speed = farm_named_number(line, "SPEED=", 0);
            double dist = 0;
            for (int t = 0; t < 4; ++t) {
                const std::string key = "T" + std::to_string(t) + "=";
                const double target = farm_named_number(line, key, head_x[t]);
                if (head_known[t])
                    dist = std::max(dist, std::abs(target - head_x[t]));
                head_x[t] = target;
                head_known[t] = 1;
            }
            if (speed > 0 && dist > 0)
                parallel_time += dist / speed;
            continue;
        }
        if (line.empty() || line[0] == ';')
            continue;
        if (line.rfind("G0", 0) != 0 && line.rfind("G1", 0) != 0)
            continue;

        timed += line;
        timed += '\n';

        double x = 0;
        if (farm_word_value(line, 'X', x)) {
            if (active_tools.size() > 1) {
                const double dx = x - head_x[tool];
                for (int head : active_tools)
                    head_x[head] += dx;
            } else {
                head_x[tool] = x;
            }
            head_known[tool] = 1;
        }

        double e = 0;
        if (!farm_word_value(line, 'E', e))
            continue;
        const double delta = relative_e ? e : e - e_position;
        e_position = relative_e ? e_position + e : e;
        const bool moves_xy = line.find('X') != std::string::npos || line.find('Y') != std::string::npos ||
                              line.find('x') != std::string::npos || line.find('y') != std::string::npos;
        if (delta <= 0 || !moves_xy)
            continue;
        if (active_tools.size() > 1) {
            for (int head : active_tools)
                filament_mm[head] += delta;
        } else {
            filament_mm[tool] += delta;
        }
    }

    GCodeProcessor processor;
    processor.reset();
    processor.initialize(path);
    processor.initialize_result_moves();
    processor.apply_config(config);
    processor.process_buffer(timed);
    processor.finalize(false);

    const GCodeProcessorResult& timed_result = processor.get_result();
    result.print_statistics.modes = timed_result.print_statistics.modes;
    // A disabled stealth estimate is stored as time 0. Adding the head-parking
    // time to that zero would make the preview offer a stealth time that was never calculated.
    for (PrintEstimatedStatistics::Mode& mode : result.print_statistics.modes) {
        if (mode.time > 0.0)
            mode.time += float(parallel_time);
    }
    result.print_statistics.total_extruder_changes = tool_changes;
    result.print_statistics.total_filament_changes = tool_changes;

    auto pad = [](std::vector<float>& values, float fallback) {
        if (values.empty())
            values.push_back(fallback);
        while (values.size() < 4)
            values.push_back(values.front());
    };
    pad(result.filament_diameters, 1.75f);
    pad(result.filament_densities, 1.24f);
    pad(result.filament_costs, 0.f);
    if (result.filaments_count < 4)
        result.filaments_count = 4;

    result.print_statistics.model_volumes_per_extruder.clear();
    result.print_statistics.total_volumes_per_extruder.clear();
    result.print_statistics.support_volumes_per_extruder.clear();
    result.print_statistics.wipe_tower_volumes_per_extruder.clear();
    result.print_statistics.flush_per_filament.clear();
    for (int t = 0; t < 4; ++t) {
        const double radius = 0.5 * result.filament_diameters[t];
        const double volume = filament_mm[t] * M_PI * radius * radius;
        result.print_statistics.model_volumes_per_extruder[size_t(t)] = volume;
        result.print_statistics.total_volumes_per_extruder[size_t(t)] = volume;
    }
    return result.print_statistics.modes[0].time > 0.f;
}

namespace {

std::string farm_resolved_setting(const ModelObject& object, const DynamicPrintConfig* print_config, const std::string& key)
{
    if (object.config.has(key))
        return object.config.opt_serialize(key);
    if (print_config && print_config->has(key))
        return print_config->opt_serialize(key);
    return {};
}

bool farm_object_painted(const ModelObject& object)
{
    for (const ModelVolume* volume : object.volumes) {
        if (volume->is_model_part() && volume->is_mm_painted())
            return true;
    }
    return false;
}

void farm_bed_bounds(const std::string& printable_area, double& bx0, double& by0, double& bx1, double& by1)
{
    std::vector<double> bed;
    if (!printable_area.empty()) {
        std::string text = printable_area;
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

double farm_purge_band_top(double first_layer_z, double filament_diameter)
{
    const double h = first_layer_z > 0 ? first_layer_z : 0.2;
    const double d = filament_diameter > 0 ? filament_diameter : 1.75;
    const double w = 0.15 * std::acos(-1.0) * (d / 2.0) * (d / 2.0) / h;
    const double lane_a = w / 2.0 + 0.1;
    const double lane_b = lane_a + w + 0.7;
    return lane_b + w / 2.0;
}

// Same Y window the Farm planner uses for one slot per head: mesh coverage
// above the prime lines. Tool-offset Y span is reserved the same way.
double farm_usable_y(const QuadroFarmUnitRequest& request)
{
    if (request.profile && request.profile->ok) {
        double bx0, by0, bx1, by1;
        farm_bed_bounds(request.printable_area, bx0, by0, bx1, by1);
        (void)bx0;
        (void)bx1;
        const double filament = request.profile->extruders[0].filament_diameter;
        const double uy0 = std::max(by0, std::max(request.profile->mesh.min_y, farm_purge_band_top(request.first_layer_z, filament) + 1.0));
        const double uy1 = std::min(by1, request.profile->mesh.max_y);
        double dy = 0;
        for (int t = 1; t < 4; ++t)
            dy = std::max(dy, std::abs(request.profile->offsets[t].y - request.profile->offsets[0].y));
        for (int a = 0; a < 4; ++a)
            for (int b = a + 1; b < 4; ++b)
                dy = std::max(dy, std::abs(request.profile->offsets[a].y - request.profile->offsets[b].y));
        return std::max(0.0, uy1 - uy0 - dy);
    }
    return request.bed_y_span;
}

bool farm_plan_rejects_unit(const QuadroFarmUnitRequest& request, const QuadroModelFootprint& footprint, double height)
{
    if (!request.profile || !request.profile->ok)
        return false;
    const QuadroFarmPlan plan = quadro_farm_preview_plan(*request.profile, footprint, 4, request.first_layer_z,
                                                         request.layer_height, request.nozzle, height, request.printable_area);
    for (const QuadroFarmError& error : plan.errors) {
        if (error.code == "PLAN_DOES_NOT_FIT" || error.code == "PLAN_PURGE_LANES" || error.code == "PLAN_BED_BOUNDS")
            return true;
    }
    return false;
}

std::string farm_unit_fit_message(double unit_mm, double usable_mm, int fit_count)
{
    std::ostringstream out;
    out << "The Farm unit is " << std::lround(unit_mm) << " mm, usable area is " << std::lround(usable_mm)
        << " mm. At most " << fit_count << " models fit.";
    return out.str();
}

bool farm_range_config_equal(const ModelConfig& left, const ModelConfig& right)
{
    if (left.keys().size() != right.keys().size())
        return false;
    for (const std::string& key : left.keys()) {
        if (!right.has(key) || left.opt_serialize(key) != right.opt_serialize(key))
            return false;
    }
    return true;
}

void farm_append_config(std::ostringstream& out, const ModelConfig& config)
{
    std::vector<std::string> keys = config.keys();
    std::sort(keys.begin(), keys.end());
    for (const std::string& key : keys)
        out << '#' << key << '=' << config.opt_serialize(key);
}

struct FarmUnitItem {
    size_t index = 0;
    size_t instance = 0;
    BoundingBoxf3 box;
};

// Plate order is kept. Each next model goes to the currently shortest column,
// which fills equal models row by row and balances mixed heights.
struct FarmColumnLayout {
    int columns = 1;
    std::vector<int> column_of;
    std::vector<double> local_y;
    std::vector<double> column_width;
    double width = 0;
    double height = 0;
};

FarmColumnLayout farm_column_layout(const std::vector<FarmUnitItem>& items, int columns, double gap)
{
    FarmColumnLayout out;
    out.columns = std::max(1, columns);
    out.column_of.assign(items.size(), 0);
    out.local_y.assign(items.size(), 0);
    out.column_width.assign(size_t(out.columns), 0);
    std::vector<double> column_height(size_t(out.columns), 0);
    std::vector<int> column_count(size_t(out.columns), 0);
    for (size_t i = 0; i < items.size(); ++i) {
        int best = 0;
        for (int column = 1; column < out.columns; ++column) {
            if (column_height[size_t(column)] < column_height[size_t(best)] - 1e-9)
                best = column;
        }
        const double height = items[i].box.size().y();
        const double width = items[i].box.size().x();
        out.column_of[i] = best;
        out.local_y[i] = column_count[size_t(best)] == 0 ? 0.0 : column_height[size_t(best)] + gap;
        column_height[size_t(best)] = out.local_y[i] + height;
        column_count[size_t(best)] += 1;
        out.column_width[size_t(best)] = std::max(out.column_width[size_t(best)], width);
    }
    out.width = gap * double(out.columns - 1);
    for (int column = 0; column < out.columns; ++column) {
        out.height = std::max(out.height, column_height[size_t(column)]);
        out.width += out.column_width[size_t(column)];
    }
    return out;
}

QuadroModelFootprint farm_layout_footprint(const std::vector<FarmUnitItem>& items, const FarmColumnLayout& layout,
                                           const QuadroFarmUnitRequest& request, double front_y)
{
    std::vector<double> column_left(size_t(layout.columns), 0);
    double cursor = request.column_x - 0.5 * layout.width;
    for (int column = 0; column < layout.columns; ++column) {
        column_left[size_t(column)] = cursor;
        cursor += layout.column_width[size_t(column)] + request.min_gap;
    }
    QuadroModelFootprint footprint;
    footprint.min_x = footprint.min_y = 1e300;
    footprint.max_x = footprint.max_y = -1e300;
    for (size_t i = 0; i < items.size(); ++i) {
        const int column = layout.column_of[i];
        const double width = items[i].box.size().x();
        const double height = items[i].box.size().y();
        const double min_x = column_left[size_t(column)] + 0.5 * (layout.column_width[size_t(column)] - width);
        const double min_y = front_y + layout.local_y[i];
        footprint.min_x = std::min(footprint.min_x, min_x);
        footprint.max_x = std::max(footprint.max_x, min_x + width);
        footprint.min_y = std::min(footprint.min_y, min_y);
        footprint.max_y = std::max(footprint.max_y, min_y + height);
    }
    footprint.min_x -= request.plate_origin.x();
    footprint.max_x -= request.plate_origin.x();
    footprint.min_y -= request.plate_origin.y();
    footprint.max_y -= request.plate_origin.y();
    return footprint;
}

int farm_layout_copies(const QuadroFarmUnitRequest& request, const QuadroModelFootprint& footprint, double height)
{
    if (!request.profile || !request.profile->ok || footprint.empty())
        return 0;
    const QuadroFarmPlan plan = quadro_farm_preview_plan(*request.profile, footprint, 0, request.first_layer_z,
                                                         request.layer_height, request.nozzle, height, request.printable_area);
    return plan.ok() ? plan.count : 0;
}

} // namespace

bool quadro_farm_build_unit(const Model& source, const QuadroFarmUnitRequest& request, Model& slice_model, QuadroFarmUnit& unit)
{
    unit = {};
    slice_model.clear_objects();
    unit.model_count = int(request.object_indices.size());
    if (request.object_indices.empty()) {
        unit.errors = quadro_farm_input_errors(0, 0, false);
        return false;
    }

    const bool have_instances = request.instance_indices.size() == request.object_indices.size();
    bool painted = false;
    using Item = FarmUnitItem;
    std::vector<Item> items;
    for (size_t i = 0; i < request.object_indices.size(); ++i) {
        const size_t index = request.object_indices[i];
        if (index >= source.objects.size()) {
            add_error(unit.errors, "SLICE_EMPTY", "Farm Mode needs at least one model on the plate.");
            return false;
        }
        const ModelObject* object = source.objects[index];
        const size_t instance = have_instances ? request.instance_indices[i] : 0;
        if (instance >= object->instances.size()) {
            add_error(unit.errors, "SLICE_EMPTY", "Farm Mode needs at least one model on the plate.");
            return false;
        }
        painted = painted || farm_object_painted(*object);
        Item item;
        item.index = index;
        item.instance = instance;
        item.box = object->instance_bounding_box(instance);
        items.push_back(item);
    }
    unit.model_count = int(items.size());
    unit.errors = quadro_farm_input_errors(unit.model_count, unit.model_count, painted);
    if (!unit.errors.empty())
        return false;

    if (unit.model_count == 1) {
        const BoundingBoxf3& box = items.front().box;
        unit.footprint.min_x = box.min.x() - request.plate_origin.x();
        unit.footprint.min_y = box.min.y() - request.plate_origin.y();
        unit.footprint.max_x = box.max.x() - request.plate_origin.x();
        unit.footprint.max_y = box.max.y() - request.plate_origin.y();
        unit.height = box.max.z() - box.min.z();
        return true;
    }

    std::stable_sort(items.begin(), items.end(), [](const Item& a, const Item& b) {
        const double ay = 0.5 * (a.box.min.y() + a.box.max.y());
        const double by = 0.5 * (b.box.min.y() + b.box.max.y());
        if (std::abs(ay - by) > 1e-6)
            return ay < by;
        if (a.index != b.index)
            return a.index < b.index;
        return a.instance < b.instance;
    });

    const ModelObject* first = source.objects[items.front().index];
    static const char* k_settings[] = {
        "layer_height", "initial_layer_print_height", "nozzle_temperature", "nozzle_temperature_initial_layer",
        "hot_plate_temp", "hot_plate_temp_initial_layer", "extruder", "enable_arc_fitting", "filament_type"
    };
    for (size_t i = 1; i < items.size(); ++i) {
        const ModelObject* object = source.objects[items[i].index];
        if (!object->layer_height_profile.empty() || !first->layer_height_profile.empty()) {
            add_error(unit.errors, "SLICE_UNIT_SETTING",
                      object->name + " has a layer height profile that cannot be moved onto the Farm unit.");
            return false;
        }
        for (const char* key : k_settings) {
            const std::string left = farm_resolved_setting(*first, request.print_config, key);
            const std::string right = farm_resolved_setting(*object, request.print_config, key);
            if (left != right) {
                add_error(unit.errors, "SLICE_UNIT_SETTING",
                          object->name + " differs from " + first->name + " in " + key +
                          " (" + right + " vs " + left + ").");
                return false;
            }
        }
        for (const std::string& key : object->config.keys()) {
            const std::string left = farm_resolved_setting(*first, request.print_config, key);
            const std::string right = farm_resolved_setting(*object, request.print_config, key);
            if (left != right) {
                add_error(unit.errors, "SLICE_UNIT_SETTING",
                          object->name + " differs from " + first->name + " in " + key +
                          " (" + right + " vs " + left + ").");
                return false;
            }
        }
        for (const std::string& key : first->config.keys()) {
            if (object->config.has(key))
                continue;
            const std::string left = farm_resolved_setting(*first, request.print_config, key);
            const std::string right = farm_resolved_setting(*object, request.print_config, key);
            if (left != right) {
                add_error(unit.errors, "SLICE_UNIT_SETTING",
                          object->name + " differs from " + first->name + " in " + key +
                          " (" + right + " vs " + left + ").");
                return false;
            }
        }
    }
    if (!first->layer_height_profile.empty()) {
        add_error(unit.errors, "SLICE_UNIT_SETTING",
                  first->name + " has a layer height profile that cannot be moved onto the Farm unit.");
        return false;
    }

    ModelObject* merged = slice_model.add_object();
    merged->name = "Farm unit";
    merged->config.assign_config(first->config);
    merged->add_instance();
    merged->instances.front()->set_transformation(Geometry::Transformation());

    const double front_y = items.front().box.min.y();
    double model_height = 0;
    for (const Item& item : items)
        model_height = std::max(model_height, item.box.size().z());

    const auto layout_started = std::chrono::steady_clock::now();
    std::vector<FarmColumnLayout> candidates;
    const bool score_layouts = request.profile && request.profile->ok;
    const int column_limit = score_layouts ? unit.model_count : 1;
    for (int columns = 1; columns <= column_limit; ++columns) {
        FarmColumnLayout layout = farm_column_layout(items, columns, request.min_gap);
        if (request.head_x_span > 0 && layout.width > request.head_x_span + 1e-6) {
            if (columns == 1) {
                add_error(unit.errors, "SLICE_UNIT_FIT", "The Farm unit is wider than one head can reach.");
                slice_model.clear_objects();
                return false;
            }
            break;
        }
        candidates.push_back(std::move(layout));
    }
    if (candidates.empty()) {
        add_error(unit.errors, "SLICE_UNIT_FIT", "The Farm unit is wider than one head can reach.");
        slice_model.clear_objects();
        return false;
    }

    int chosen = 0;
    for (size_t i = 0; i < candidates.size(); ++i) {
        const QuadroModelFootprint footprint = farm_layout_footprint(items, candidates[i], request, front_y);
        QuadroFarmLayoutScore score;
        score.columns = candidates[i].columns;
        score.copies = score_layouts ? farm_layout_copies(request, footprint, model_height) : 0;
        score.score = score.copies * unit.model_count;
        unit.layouts.push_back(score);
        BOOST_LOG_TRIVIAL(info) << "[FarmUnit] columns=" << score.columns << " copies=" << score.copies
                                << " score=" << score.score;
        if (score.score > unit.layouts[size_t(chosen)].score ||
            (score.score == unit.layouts[size_t(chosen)].score && score.columns < unit.layouts[size_t(chosen)].columns))
            chosen = int(i);
    }
    const FarmColumnLayout& layout = candidates[size_t(chosen)];
    unit.columns = layout.columns;
    unit.copies = unit.layouts[size_t(chosen)].copies;

    std::vector<double> column_left(size_t(layout.columns), 0);
    double cursor_x = request.column_x - 0.5 * layout.width;
    for (int column = 0; column < layout.columns; ++column) {
        column_left[size_t(column)] = cursor_x;
        cursor_x += layout.column_width[size_t(column)] + request.min_gap;
    }
    for (size_t i = 0; i < items.size(); ++i) {
        const Item& item = items[i];
        const ModelObject* object = source.objects[item.index];
        const Transform3d instance_matrix = object->instances[item.instance]->get_matrix();
        const int column = layout.column_of[i];
        const double target_cx = column_left[size_t(column)] + 0.5 * layout.column_width[size_t(column)];
        const double dx = target_cx - 0.5 * (item.box.min.x() + item.box.max.x());
        const double dy = front_y + layout.local_y[i] - item.box.min.y();
        const Transform3d shift = Geometry::translation_transform(Vec3d(dx, dy, 0));
        for (const ModelVolume* volume : object->volumes) {
            ModelVolume* copy = merged->add_volume(*volume);
            copy->set_transformation(shift * instance_matrix * volume->get_matrix());
            if (!copy->config.has("extruder") && object->config.has("extruder"))
                copy->config.set_key_value("extruder", object->config.option("extruder")->clone());
        }
    }
    // Ranges are stored in print Z from the bed. Farm merge keeps world Z, so the
    // same limits still cover the same layers. A range is copied only when every
    // other model that occupies that Z has the same range.
    for (const Item& item : items) {
        const ModelObject* object = source.objects[item.index];
        for (const auto& range : object->layer_config_ranges) {
            for (const Item& other_item : items) {
                if (other_item.index == item.index)
                    continue;
                const bool overlaps = range.first.first < other_item.box.max.z() - 1e-6
                    && range.first.second > other_item.box.min.z() + 1e-6;
                if (!overlaps)
                    continue;
                const ModelObject* other = source.objects[other_item.index];
                const auto found = other->layer_config_ranges.find(range.first);
                if (found == other->layer_config_ranges.end() || !farm_range_config_equal(found->second, range.second)) {
                    add_error(unit.errors, "SLICE_UNIT_SETTING",
                              object->name + " height range " + std::to_string(range.first.first) + "-" +
                              std::to_string(range.first.second) + " mm cannot be moved onto the Farm unit because " +
                              other->name + " occupies the same Z.");
                    slice_model.clear_objects();
                    return false;
                }
            }
            merged->layer_config_ranges[range.first].assign_config(range.second);
        }
    }
    merged->invalidate_bounding_box();

    const BoundingBoxf3 box = merged->instance_bounding_box(size_t(0));
    unit.footprint.min_x = box.min.x() - request.plate_origin.x();
    unit.footprint.min_y = box.min.y() - request.plate_origin.y();
    unit.footprint.max_x = box.max.x() - request.plate_origin.x();
    unit.footprint.max_y = box.max.y() - request.plate_origin.y();
    unit.height = box.max.z() - box.min.z();
    unit.merged = true;

    if (request.head_x_span > 0 && unit.footprint.width() > request.head_x_span + 1e-6) {
        add_error(unit.errors, "SLICE_UNIT_FIT",
                  "The Farm unit is wider than one head can reach.");
        slice_model.clear_objects();
        unit.merged = false;
        return false;
    }
    const double usable_y = farm_usable_y(request);
    const bool too_long = score_layouts ? unit.copies < 4
                                        : ((usable_y > 0 && unit.footprint.height() > usable_y + 1e-6) ||
                                           farm_plan_rejects_unit(request, unit.footprint, unit.height));
    if (too_long) {
        int fit_count = 0;
        double used = 0;
        for (const Item& item : items) {
            const double next = fit_count == 0 ? item.box.size().y() : used + request.min_gap + item.box.size().y();
            if (usable_y > 0 && next > usable_y + 1e-6)
                break;
            used = next;
            ++fit_count;
        }
        if (fit_count >= unit.model_count)
            fit_count = std::max(0, unit.model_count - 1);
        add_error(unit.errors, "SLICE_UNIT_FIT",
                  farm_unit_fit_message(unit.footprint.height(), usable_y > 0 ? usable_y : request.bed_y_span, fit_count));
        slice_model.clear_objects();
        unit.merged = false;
        const auto layout_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - layout_started).count();
        BOOST_LOG_TRIVIAL(info) << "[FarmTiming] quadro_farm_build_unit ms=" << layout_ms
                                << " columns=" << unit.columns << " copies=" << unit.copies << " fit=0";
        return false;
    }
    const auto layout_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - layout_started).count();
    BOOST_LOG_TRIVIAL(info) << "[FarmTiming] quadro_farm_build_unit ms=" << layout_ms
                            << " columns=" << unit.columns << " copies=" << unit.copies << " fit=1";
    return true;
}

std::string quadro_farm_unit_key(const Model& source, const QuadroFarmUnitRequest& request)
{
    std::ostringstream out;
    out << std::setprecision(17);
    out << request.min_gap << ',' << request.column_x << ',' << request.head_x_span << ',' << request.bed_y_span << ','
        << request.plate_origin.x() << ',' << request.plate_origin.y() << ',' << request.plate_origin.z() << ','
        << request.first_layer_z << ',' << request.printable_area << ",layout=columns";
    if (request.profile)
        out << ',' << request.profile->fingerprint;
    const bool have_instances = request.instance_indices.size() == request.object_indices.size();
    for (size_t i = 0; i < request.object_indices.size(); ++i) {
        const size_t index = request.object_indices[i];
        out << "|o" << index << "i" << (have_instances ? request.instance_indices[i] : 0);
        if (index >= source.objects.size()) {
            out << "!";
            continue;
        }
        const ModelObject* object = source.objects[index];
        out << ':' << object->id().id << ':' << int(object->printable)
            << ':' << object->layer_height_profile.timestamp();
        std::vector<std::string> object_keys = object->config.keys();
        std::sort(object_keys.begin(), object_keys.end());
        for (const std::string& key : object_keys)
            out << '#' << key << '=' << object->config.opt_serialize(key);
        for (const auto& range : object->layer_config_ranges) {
            out << ":r" << range.first.first << ',' << range.first.second;
            farm_append_config(out, range.second);
        }
        for (const ModelInstance* instance : object->instances) {
            out << ":i" << instance->id().id << ':' << int(instance->printable);
            const double* matrix = instance->get_matrix().data();
            for (int i = 0; i < 16; ++i)
                out << ',' << matrix[i];
        }
        for (const ModelVolume* volume : object->volumes) {
            const BoundingBoxf3 mesh_box = volume->mesh().bounding_box();
            out << ":v" << volume->id().id << ':' << int(volume->type())
                << ':' << reinterpret_cast<uintptr_t>(volume->mesh_ptr().get())
                << ':' << volume->mesh().its.vertices.size() << ':' << volume->mesh().its.indices.size()
                << ':' << mesh_box.min.x() << ',' << mesh_box.min.y() << ',' << mesh_box.min.z()
                << ':' << mesh_box.max.x() << ',' << mesh_box.max.y() << ',' << mesh_box.max.z()
                << ':' << volume->supported_facets.timestamp()
                << ':' << volume->seam_facets.timestamp()
                << ':' << volume->mmu_segmentation_facets.timestamp();
            std::vector<std::string> volume_keys = volume->config.keys();
            std::sort(volume_keys.begin(), volume_keys.end());
            for (const std::string& key : volume_keys)
                out << '#' << key << '=' << volume->config.opt_serialize(key);
            const double* matrix = volume->get_matrix().data();
            for (int i = 0; i < 16; ++i)
                out << ',' << matrix[i];
        }
    }
    if (request.print_config) {
        std::vector<std::string> keys = request.print_config->keys();
        std::sort(keys.begin(), keys.end());
        for (const std::string& key : keys)
            out << '#' << key << '=' << request.print_config->opt_serialize(key);
    }
    return out.str();
}

bool quadro_farm_cached_unit(const Model& source, const QuadroFarmUnitRequest& request, Model& slice_model, QuadroFarmUnit& unit, std::string& cached_key)
{
    const std::string key = quadro_farm_unit_key(source, request);
    if (!cached_key.empty() && key == cached_key && slice_model.objects.size() == 1) {
        unit = {};
        unit.model_count = int(request.object_indices.size());
        unit.merged = unit.model_count > 1;
        const BoundingBoxf3 box = slice_model.objects.front()->instance_bounding_box(size_t(0));
        unit.footprint.min_x = box.min.x() - request.plate_origin.x();
        unit.footprint.min_y = box.min.y() - request.plate_origin.y();
        unit.footprint.max_x = box.max.x() - request.plate_origin.x();
        unit.footprint.max_y = box.max.y() - request.plate_origin.y();
        unit.height = box.max.z() - box.min.z();
        std::vector<double> column_x;
        for (const ModelVolume* volume : slice_model.objects.front()->volumes) {
            const BoundingBoxf3 volume_box = volume->mesh().bounding_box();
            const Transform3d matrix = volume->get_matrix();
            double min_x = 1e300;
            double max_x = -1e300;
            for (int corner = 0; corner < 8; ++corner) {
                const Vec3d point((corner & 1) ? volume_box.max.x() : volume_box.min.x(),
                                  (corner & 2) ? volume_box.max.y() : volume_box.min.y(),
                                  (corner & 4) ? volume_box.max.z() : volume_box.min.z());
                const double x = (matrix * point).x();
                min_x = std::min(min_x, x);
                max_x = std::max(max_x, x);
            }
            const double cx = 0.5 * (min_x + max_x);
            bool known = false;
            for (double existing : column_x) {
                if (std::abs(existing - cx) <= 1.0) {
                    known = true;
                    break;
                }
            }
            if (!known)
                column_x.push_back(cx);
        }
        unit.columns = std::max(1, int(column_x.size()));
        return true;
    }
    const bool ok = quadro_farm_build_unit(source, request, slice_model, unit);
    cached_key = (ok && unit.merged) ? key : std::string();
    return ok;
}

} // namespace Slic3r
