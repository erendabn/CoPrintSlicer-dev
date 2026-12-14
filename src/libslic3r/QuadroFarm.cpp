#include "QuadroFarm.hpp"

#include "Utils.hpp"

#include <boost/filesystem.hpp>
#include <boost/nowide/fstream.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <sstream>

namespace Slic3r {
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

bool quadro_mode_ready(QuadroProductionMode mode)
{
    return mode == QuadroProductionMode::Normal || mode == QuadroProductionMode::Farm;
}

double QuadroBedMesh::z_at(double x, double y) const
{
    if (empty())
        return 0;
    const double sx = (max_x - min_x) <= 0 ? 0 : (x - min_x) / (max_x - min_x) * (x_count - 1);
    const double sy = (max_y - min_y) <= 0 ? 0 : (y - min_y) / (max_y - min_y) * (y_count - 1);
    const int x0 = std::clamp((int)std::floor(sx), 0, x_count - 1);
    const int y0 = std::clamp((int)std::floor(sy), 0, y_count - 1);
    const int x1 = std::min(x0 + 1, x_count - 1);
    const int y1 = std::min(y0 + 1, y_count - 1);
    const double tx = std::clamp(sx - x0, 0.0, 1.0);
    const double ty = std::clamp(sy - y0, 0.0, 1.0);
    auto at = [&](int ix, int iy) { return points[iy * x_count + ix]; };
    const double z00 = at(x0, y0);
    const double z10 = at(x1, y0);
    const double z01 = at(x0, y1);
    const double z11 = at(x1, y1);
    const double z0 = z00 + (z10 - z00) * tx;
    const double z1 = z01 + (z11 - z01) * tx;
    return z0 + (z1 - z0) * ty;
}

std::vector<QuadroFarmError> quadro_farm_input_errors(int object_count, int instance_count, bool painted)
{
    std::vector<QuadroFarmError> errors;
    if (object_count < 1)
        add_error(errors, "SLICE_EMPTY", "Farm Mode needs one model on the plate.");
    if (object_count > 1 || instance_count > 1) {
        add_error(errors, "SLICE_MULTI_OBJECT",
                  "The plate has more than one object. Farm Mode slices exactly one copy of one model.");
    }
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
    const SectionMap saved = parse_cfg(saved_text);
    for (const auto& [name, body] : saved) {
        for (const auto& [key, value] : body)
            sections[name][key] = value;
    }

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
        const bool glob = include.find_first_of("*?[") != std::string::npos;
        bool found = false;
        for (const auto& [name, text] : files) {
            const std::string file_name = basename_of(name);
            if ((glob && glob_match(include, file_name)) || (!glob && (name == include || file_name == include ||
                (!base.empty() && name == base + "/" + include)))) {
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
        if (!found && !glob)
            add_error(profile.errors, "PROFILE_INCLUDE_MISSING", "printer.cfg includes " + include + " which was not found.");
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
    profile.max_z_velocity = field(printer, "max_z_velocity", 15, false, "printer", profile.errors);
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

    QuadroFarmPlan best;
    for (int count = 40; count >= 4; count -= 4) {
        QuadroFarmPlan candidate = try_count(count);
        if (candidate.ok())
            return candidate;
        best = std::move(candidate);
    }
    if (best.errors.empty())
        add_error(best.errors, "PLAN_DOES_NOT_FIT", "That many copies of this model do not fit on the measured bed.");
    return best;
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

bool quadro_farm_cache_load(const std::string& machine_id, QuadroMachineProfile& out)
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

void quadro_farm_cache_store(const QuadroMachineProfile& profile)
{
    const boost::filesystem::path path(cache_file(profile.machine_id));
    boost::filesystem::create_directories(path.parent_path());
    boost::nowide::ofstream out(path.string());
    if (out)
        write_profile(out, profile);
}

bool quadro_rewrite_farm_file(const std::string& path, const std::string& mode, int requested_count, std::string& error)
{
    if (mode != "farm")
        return true;
    const QuadroFarmJob job = quadro_farm_get_job();
    QuadroFarmPlan plan = job.plan;
    if (requested_count > 0 && requested_count != plan.count)
        plan = quadro_plan_farm(job.profile, job.footprint, requested_count);
    if (!job.profile.ok || !plan.ok()) {
        error = !plan.errors.empty() ? plan.errors.front().message :
                (!job.profile.errors.empty() ? job.profile.errors.front().message :
                 "Farm Mode has no printer calibration.");
        return false;
    }

    boost::nowide::ifstream input(path);
    if (!input) {
        error = "Farm Mode could not read the sliced G-code.";
        return false;
    }
    std::ostringstream buffer;
    buffer << input.rdbuf();
    const std::string gcode = buffer.str();
    std::vector<GLayer> layers;
    if (!parse_layers(gcode, layers, error))
        return false;

    const int foundation = std::min(5, (int)layers.size() - 1);
    const double temp = std::min(job.profile.extruders[0].max_temp, 220.0);
    const double bed = std::min(job.profile.bed_max_temp, 60.0);
    std::ostringstream out;
    out << "; Quadro Farm Mode\n";
    out << "; copies=" << plan.count << " foundation_layers=" << foundation << " mesh=" << job.profile.mesh_name << "\n";
    out << "; bed mesh embedded in Z (runtime mesh cleared). Do not enable runtime bed mesh.\n";
    out << "G90\nM83\n";
    out << "_PRINT_HOME TEMP=" << fmt_num(temp, 0) << " BED_TEMP=" << fmt_num(bed, 0) << "\n";
    out << "BED_MESH_CLEAR\n";
    out << "M190 S" << fmt_num(bed, 0) << "\n";
    out << "QUADRO_PARALLEL_MOVE";
    for (int t = 0; t < 4; ++t)
        out << " T" << t << "=" << fmt_num(job.profile.carriages[t].position_endstop, 3);
    out << " SPEED=350 MIN_CLEARANCE=" << fmt_num(job.profile.min_clearance, 2) << "\n";

    auto emit_move = [&](int tool, const QuadroFarmSlot& slot, const GMove& mv, double layer_z, bool copy) {
        const double dx = slot.x0 - job.footprint.min_x;
        const double dy = slot.y0 - job.footprint.min_y;
        const double x = mv.x + dx + (copy ? 0.0 : job.profile.offsets[tool].x);
        const double y = mv.y + dy;
        const double surface = job.profile.mesh.z_at(x + (copy ? 0 : tool * 0), y - job.profile.offsets[tool].y) + job.profile.offsets[tool].z;
        (void)layer_z;
        out << "G1 X" << fmt_num(x, 3) << " Y" << fmt_num(y, 3) << " Z" << fmt_num(mv.z + surface, 3);
        if (mv.extrude || mv.e != 0)
            out << " E" << fmt_num(mv.e, 5);
        if (mv.f > 0)
            out << " F" << fmt_num(mv.f, 0);
        out << "\n";
    };

    for (int tool = 0; tool < 4; ++tool) {
        out << "; ===== FOUNDATION T" << tool << " =====\n";
        out << "M104 T" << tool << " S" << fmt_num(temp, 0) << "\n";
        out << "M109 T" << tool << " S" << fmt_num(temp, 0) << "\n";
        out << "SET_DUAL_CARRIAGE CARRIAGE=carriage_t" << tool << " MODE=PRIMARY\n";
        out << "ACTIVATE_EXTRUDER EXTRUDER=" << (tool == 0 ? "extruder" : "extruder" + std::to_string(tool)) << "\n";
        out << "; FARM_PURGE tool=" << tool << "\n";
        // Prime lines sit on the front of the measured bed. Carriage position_min is the
        // park limit (often negative) and is not a point on the plate.
        const double bed_x0 = std::max(job.profile.mesh.min_x, job.profile.carriages[0].position_min);
        const double bed_x1 = std::min(job.profile.mesh.max_x, job.profile.carriages[3].position_max);
        const double purge_len = std::min(100.0, std::max(20.0, (bed_x1 - bed_x0) * 0.3));
        const double left = bed_x0 + 10.0;
        const double right = std::max(left, bed_x1 - 10.0 - purge_len);
        const double lane_a = std::max(job.profile.mesh.min_y, 0.0) + 1.0;
        const double lane_b = lane_a + 1.5;
        const bool left_lane = tool == 0 || tool == 2;
        const double purge_x = left_lane ? left : right;
        const double purge_y = (tool < 2) ? lane_a : lane_b;
        const double purge_z = 0.2 + job.profile.mesh.z_at(purge_x, purge_y) + job.profile.offsets[tool].z;
        const double cmd_x = purge_x + job.profile.offsets[tool].x;
        const double cmd_y = purge_y + job.profile.offsets[tool].y;
        out << "G1 X" << fmt_num(cmd_x, 3) << " Y" << fmt_num(cmd_y, 3) << " Z" << fmt_num(purge_z, 3) << " F1200\n";
        out << "G1 X" << fmt_num(cmd_x + purge_len, 3) << " E1.5 F600\n";
        for (int layer_index = 0; layer_index < foundation; ++layer_index) {
            for (const QuadroFarmSlot& slot : plan.slots) {
                if (slot.tool != tool)
                    continue;
                out << "; FARM_PART layer=" << (layer_index + 1) << " slot=" << slot.index << " tools=" << tool << "\n";
                for (const GMove& mv : layers[layer_index].moves)
                    emit_move(tool, slot, mv, layers[layer_index].z, false);
            }
        }
    }

    out << "; ===== COPY MODE =====\n";
    out << "SET_DUAL_CARRIAGE CARRIAGE=carriage_t0 MODE=PRIMARY\n";
    out << "ACTIVATE_EXTRUDER EXTRUDER=extruder\n";
    for (int tool = 1; tool < 4; ++tool) {
        out << "SET_DUAL_CARRIAGE CARRIAGE=carriage_t" << tool << " MODE=COPY\n";
        out << "SYNC_EXTRUDER_MOTION EXTRUDER=extruder" << tool << " MOTION_QUEUE=extruder\n";
    }
    for (int layer_index = foundation; layer_index < (int)layers.size(); ++layer_index) {
        out << "SET_PRINT_STATS_INFO TOTAL_LAYER=" << layers.size() << " CURRENT_LAYER=" << (layer_index + 1) << "\n";
        for (const QuadroFarmSlot& slot : plan.slots) {
            if (slot.tool != 0)
                continue;
            out << "; FARM_PART layer=" << (layer_index + 1) << " slot=" << slot.index << " tools=0,1,2,3\n";
            for (const GMove& mv : layers[layer_index].moves)
                emit_move(0, slot, mv, layers[layer_index].z, true);
        }
    }
    out << "QUADRO_PARALLEL_MOVE";
    for (int t = 0; t < 4; ++t)
        out << " T" << t << "=" << fmt_num(job.profile.carriages[t].position_endstop, 3);
    out << " SPEED=350 MIN_CLEARANCE=" << fmt_num(job.profile.min_clearance, 2) << "\n";
    out << "TURN_OFF_HEATERS\n";
    out << "BED_MESH_PROFILE LOAD=" << job.profile.mesh_name << "\n";
    for (int t = 0; t < 4; ++t)
        out << "SET_FAN_SPEED FAN=fan_t" << t << " SPEED=0\n";

    boost::nowide::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output) {
        error = "Farm Mode could not write the G-code.";
        return false;
    }
    output << out.str();
    return true;
}

} // namespace Slic3r
