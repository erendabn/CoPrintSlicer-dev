#include "QuadroCalibCache.hpp"

#include "Utils.hpp"

#include <boost/filesystem.hpp>
#include <boost/nowide/fstream.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <map>
#include <mutex>
#include <sstream>

namespace Slic3r {
namespace {

std::mutex g_mutex;
QuadroCalibStatus   g_status;
QuadroCalibTimeouts g_timeouts;
std::string         g_slice_fingerprint;
std::string         g_slice_dev_id;
std::map<std::string, std::chrono::steady_clock::time_point> g_unreachable_until;

std::string safe_id(const std::string& dev_id)
{
    std::string safe;
    for (unsigned char c : dev_id) {
        if (std::isalnum(c))
            safe.push_back((char) c);
        else
            safe.push_back('_');
    }
    if (safe.empty())
        safe = "machine";
    return safe;
}

boost::filesystem::path printer_dir(const std::string& dev_id)
{
    return boost::filesystem::path(data_dir()) / "quadro_farm" / safe_id(dev_id);
}

boost::filesystem::path record_path(const std::string& dev_id)
{
    return printer_dir(dev_id) / "record.json";
}

boost::filesystem::path legacy_path(const std::string& dev_id)
{
    return boost::filesystem::path(data_dir()) / "quadro_farm" / (safe_id(dev_id) + ".profile");
}

std::string basename_of(const std::string& name)
{
    const auto slash = name.find_last_of("/\\");
    return slash == std::string::npos ? name : name.substr(slash + 1);
}

std::string trim_copy(std::string text)
{
    while (!text.empty() && std::isspace((unsigned char) text.front()))
        text.erase(text.begin());
    while (!text.empty() && std::isspace((unsigned char) text.back()))
        text.pop_back();
    return text;
}

long long mtime_ms(double mtime)
{
    return (long long) std::llround(mtime * 1000.0);
}

const std::string* find_file(const std::map<std::string, std::string>& files, const std::string& want)
{
    auto it = files.find(want);
    if (it != files.end())
        return &it->second;
    const std::string base = basename_of(want);
    for (const auto& [name, text] : files) {
        if (basename_of(name) == base)
            return &text;
    }
    return nullptr;
}

std::string resolve_name(const std::map<std::string, std::string>& files, const std::string& want)
{
    if (files.count(want))
        return want;
    const std::string base = basename_of(want);
    for (const auto& [name, text] : files) {
        (void) text;
        if (basename_of(name) == base)
            return name;
    }
    return want;
}

std::vector<std::string> includes_in_text(const std::string& text)
{
    std::vector<std::string> includes;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        line = trim_copy(line);
        if (line.rfind("[include ", 0) != 0 || line.empty() || line.back() != ']')
            continue;
        std::string include = trim_copy(line.substr(9, line.size() - 10));
        if (include.empty() || include.find_first_of("*?[") != std::string::npos)
            continue;
        includes.push_back(std::move(include));
    }
    return includes;
}

void collect_includes(const std::map<std::string, std::string>& files, const std::string& name,
                      std::vector<std::string>& tracked, std::vector<std::string>& pending)
{
    const std::string* text = find_file(files, name);
    if (text == nullptr)
        return;
    for (const std::string& include : includes_in_text(*text)) {
        const std::string resolved = resolve_name(files, include);
        if (std::find(tracked.begin(), tracked.end(), resolved) != tracked.end())
            continue;
        tracked.push_back(resolved);
        pending.push_back(resolved);
    }
}

nlohmann::json record_json(const QuadroCalibRecord& record)
{
    nlohmann::json json;
    json["dev_id"]      = record.dev_id;
    json["fetched_at"]  = record.fetched_at;
    json["fingerprint"] = record.fingerprint;
    json["mesh_name"]   = record.mesh_name;
    json["files"]       = record.files;
    json["stamps"]      = nlohmann::json::array();
    for (const QuadroCalibFileStamp& stamp : record.stamps) {
        json["stamps"].push_back({
            {"name", stamp.name},
            {"mtime", stamp.mtime},
            {"size", stamp.size}
        });
    }
    return json;
}

bool write_atomic(const boost::filesystem::path& path, const std::string& text)
{
    boost::filesystem::create_directories(path.parent_path());
    const boost::filesystem::path partial = path.string() + ".partial";
    {
        boost::nowide::ofstream out(partial.string());
        if (!out)
            return false;
        out << text;
        if (!out)
            return false;
    }
    boost::system::error_code ec;
    boost::filesystem::rename(partial, path, ec);
    if (!ec)
        return true;
    boost::filesystem::remove(path, ec);
    boost::filesystem::rename(partial, path, ec);
    return !ec;
}

} // namespace

std::vector<std::string> quadro_calib_includes_in(const std::string& text)
{
    return includes_in_text(text);
}

std::vector<std::string> quadro_calib_tracked_names(const std::map<std::string, std::string>& files)
{
    std::vector<std::string> tracked;
    std::string printer;
    for (const auto& [name, text] : files) {
        (void) text;
        if (basename_of(name) == "printer.cfg")
            printer = name;
    }
    if (printer.empty())
        return tracked;
    tracked.push_back(printer);
    std::vector<std::string> pending{printer};
    while (!pending.empty()) {
        const std::string current = pending.back();
        pending.pop_back();
        collect_includes(files, current, tracked, pending);
    }
    for (const auto& [name, text] : files) {
        (void) text;
        if (basename_of(name) == "bed_pin_offsets.json" &&
            std::find(tracked.begin(), tracked.end(), name) == tracked.end())
            tracked.push_back(name);
    }
    std::sort(tracked.begin(), tracked.end());
    return tracked;
}

std::vector<QuadroCalibFileStamp> quadro_calib_filter_stamps(const std::vector<QuadroCalibFileStamp>& stamps,
                                                            const std::vector<std::string>& tracked)
{
    std::vector<QuadroCalibFileStamp> out;
    for (const QuadroCalibFileStamp& stamp : stamps) {
        const std::string base = basename_of(stamp.name);
        for (const std::string& name : tracked) {
            if (stamp.name == name || basename_of(name) == base) {
                out.push_back(stamp);
                break;
            }
        }
    }
    return out;
}

bool quadro_calib_stamps_equal(const std::vector<QuadroCalibFileStamp>& cached,
                               const std::vector<QuadroCalibFileStamp>& remote)
{
    if (cached.size() != remote.size() || cached.empty())
        return false;
    std::vector<QuadroCalibFileStamp> a = cached;
    std::vector<QuadroCalibFileStamp> b = remote;
    auto by_name = [](const QuadroCalibFileStamp& x, const QuadroCalibFileStamp& y) { return x.name < y.name; };
    std::sort(a.begin(), a.end(), by_name);
    std::sort(b.begin(), b.end(), by_name);
    for (size_t i = 0; i < a.size(); ++i) {
        if (a[i].name != b[i].name || a[i].size != b[i].size || mtime_ms(a[i].mtime) != mtime_ms(b[i].mtime))
            return false;
    }
    return true;
}

bool quadro_calib_needs_download(const QuadroCalibRecord& cached,
                                 const std::vector<QuadroCalibFileStamp>& remote,
                                 bool force)
{
    if (force)
        return true;
    if (cached.files.empty() || cached.stamps.empty() || remote.empty())
        return true;
    const std::vector<std::string> tracked = quadro_calib_tracked_names(cached.files);
    if (tracked.empty())
        return true;
    return !quadro_calib_stamps_equal(quadro_calib_filter_stamps(cached.stamps, tracked),
                                      quadro_calib_filter_stamps(remote, tracked));
}

bool quadro_calib_cache_load(const std::string& dev_id, QuadroCalibRecord& out)
{
    if (dev_id.empty())
        return false;
    boost::nowide::ifstream in(record_path(dev_id).string());
    if (!in)
        return false;
    nlohmann::json json = nlohmann::json::parse(in, nullptr, false);
    if (!json.is_object())
        return false;
    QuadroCalibRecord record;
    record.dev_id      = json.value("dev_id", dev_id);
    record.fetched_at  = json.value("fetched_at", "");
    record.fingerprint = json.value("fingerprint", "");
    record.mesh_name   = json.value("mesh_name", "");
    if (json.contains("files") && json["files"].is_object()) {
        for (auto it = json["files"].begin(); it != json["files"].end(); ++it) {
            if (it.value().is_string())
                record.files[it.key()] = it.value().get<std::string>();
        }
    }
    if (json.contains("stamps") && json["stamps"].is_array()) {
        for (const auto& item : json["stamps"]) {
            if (!item.is_object())
                continue;
            QuadroCalibFileStamp stamp;
            stamp.name  = item.value("name", "");
            stamp.mtime = item.value("mtime", 0.0);
            stamp.size  = item.value("size", (long long) 0);
            if (!stamp.name.empty())
                record.stamps.push_back(std::move(stamp));
        }
    }
    if (record.files.empty() && record.fingerprint.empty())
        return false;
    record.dev_id = dev_id;
    out = std::move(record);
    return true;
}

void quadro_calib_cache_store(const QuadroCalibRecord& record)
{
    if (record.dev_id.empty())
        return;
    if (record.files.empty() && record.fingerprint.empty())
        return;
    write_atomic(record_path(record.dev_id), record_json(record).dump());
    if (!record.files.empty()) {
        boost::system::error_code ec;
        boost::filesystem::remove(legacy_path(record.dev_id), ec);
    }
}

void quadro_calib_cache_erase(const std::string& dev_id)
{
    if (dev_id.empty())
        return;
    boost::system::error_code ec;
    boost::filesystem::remove_all(printer_dir(dev_id), ec);
    boost::filesystem::remove(legacy_path(dev_id), ec);
    quadro_calib_clear_unreachable(dev_id);
}

void quadro_calib_set_status(const QuadroCalibStatus& status)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    g_status = status;
}

QuadroCalibStatus quadro_calib_get_status()
{
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_status;
}

void quadro_calib_set_timeouts(const QuadroCalibTimeouts& timeouts)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    g_timeouts = timeouts;
    if (g_timeouts.connect_s < 1)
        g_timeouts.connect_s = 1;
    if (g_timeouts.metadata_s < 1)
        g_timeouts.metadata_s = 1;
    if (g_timeouts.download_s < 1)
        g_timeouts.download_s = 1;
    if (g_timeouts.unreachable_s < 1)
        g_timeouts.unreachable_s = 1;
}

QuadroCalibTimeouts quadro_calib_get_timeouts()
{
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_timeouts;
}

void quadro_calib_remember_unreachable(const std::string& dev_id)
{
    if (dev_id.empty())
        return;
    std::lock_guard<std::mutex> lock(g_mutex);
    g_unreachable_until[dev_id] = std::chrono::steady_clock::now() + std::chrono::seconds(g_timeouts.unreachable_s);
}

void quadro_calib_clear_unreachable(const std::string& dev_id)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    if (dev_id.empty())
        g_unreachable_until.clear();
    else
        g_unreachable_until.erase(dev_id);
}

bool quadro_calib_unreachable_remembered(const std::string& dev_id)
{
    if (dev_id.empty())
        return false;
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_unreachable_until.find(dev_id);
    if (it == g_unreachable_until.end())
        return false;
    if (std::chrono::steady_clock::now() >= it->second) {
        g_unreachable_until.erase(it);
        return false;
    }
    return true;
}

void quadro_calib_set_slice_fingerprint(const std::string& dev_id, const std::string& fingerprint)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    g_slice_dev_id      = dev_id;
    g_slice_fingerprint = fingerprint;
}

std::string quadro_calib_slice_fingerprint()
{
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_slice_fingerprint;
}

std::string quadro_calib_slice_dev_id()
{
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_slice_dev_id;
}

void quadro_calib_clear_slice_fingerprint()
{
    std::lock_guard<std::mutex> lock(g_mutex);
    g_slice_fingerprint.clear();
    g_slice_dev_id.clear();
}

bool quadro_calib_slice_is_estimated()
{
    return quadro_calib_slice_fingerprint() == k_quadro_estimated_fingerprint;
}

bool quadro_calib_export_blocked(const std::string& slice_fingerprint, const std::string& printer_fingerprint)
{
    if (slice_fingerprint.empty())
        return false;
    if (slice_fingerprint == k_quadro_estimated_fingerprint)
        return true;
    return printer_fingerprint.empty() || slice_fingerprint != printer_fingerprint;
}

QuadroMachineProfile quadro_calib_estimated_profile()
{
    QuadroMachineProfile profile;
    profile.ok = true;
    profile.fingerprint = k_quadro_estimated_fingerprint;
    profile.mesh_name = "estimated";
    profile.mesh.name = "estimated";
    profile.mesh.min_x = 0;
    profile.mesh.max_x = 300;
    profile.mesh.min_y = 0;
    profile.mesh.max_y = 300;
    profile.mesh.x_count = 3;
    profile.mesh.y_count = 3;
    profile.mesh.points.assign(9, 0.0);
    std::string mesh_error;
    profile.mesh.build(mesh_error);
    profile.carriages[0] = {0, 120, 0};
    profile.carriages[1] = {60, 200, 150};
    profile.carriages[2] = {120, 260, 210};
    profile.carriages[3] = {180, 300, 270};
    profile.carriage_y = {0, 300, 0};
    profile.carriage_z = {0, 300, 0};
    for (int t = 0; t < 4; ++t) {
        profile.extruders[t].nozzle_diameter = 0.4;
        profile.extruders[t].filament_diameter = 1.75;
        profile.extruders[t].max_temp = 300;
        profile.extruders[t].fan = "fan_t" + std::to_string(t);
        profile.offsets[t] = {};
    }
    profile.has_print_home = true;
    profile.has_m109 = true;
    profile.has_m190 = true;
    profile.mesh_names.push_back("estimated");
    return profile;
}

} // namespace Slic3r
