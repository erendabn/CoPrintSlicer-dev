// src/slic3r must include this as "../../libslic3r/QuadroCalibCache.hpp".
// "libslic3r/QuadroCalibCache.hpp" is found through -isystem, so Xcode -MMD omits it from the .d file.
// A struct change then leaves the old .o linked and the slicer crashes.
#pragma once

#include "QuadroFarm.hpp"

#include <map>
#include <string>
#include <vector>

namespace Slic3r {

enum class QuadroCalibState {
    Current,
    Checking,
    Downloading,
    Unreachable,
    Missing
};

struct QuadroCalibFileStamp
{
    std::string name;
    double      mtime = 0;
    long long   size  = 0;
};

struct QuadroCalibRecord
{
    std::string                        dev_id;
    std::string                        fetched_at;
    std::string                        fingerprint;
    std::string                        mesh_name;
    std::map<std::string, std::string> files;
    std::vector<QuadroCalibFileStamp>  stamps;
};

struct QuadroCalibTimeouts
{
    int connect_s       = 2;
    int metadata_s      = 3;
    int download_s      = 8;
    int unreachable_s   = 60;
};

struct QuadroCalibStatus
{
    QuadroCalibState state            = QuadroCalibState::Missing;
    int              download_percent = 0;
    std::string      fetched_at;
    std::string      dev_id;
};

inline constexpr const char* k_quadro_estimated_fingerprint = "estimated";

// [include] names in one config file. Globs are skipped.
std::vector<std::string> quadro_calib_includes_in(const std::string& text);

// printer.cfg, every file reached through its [include] chain, and bed_pin_offsets.json.
// SAVE_CONFIG backups such as printer-YYYYMMDD_HHMMSS.cfg are left out.
std::vector<std::string> quadro_calib_tracked_names(const std::map<std::string, std::string>& files);

std::vector<QuadroCalibFileStamp> quadro_calib_filter_stamps(const std::vector<QuadroCalibFileStamp>& stamps,
                                                            const std::vector<std::string>& tracked);

// Same names, sizes and mtimes (millisecond) means the printer files did not change.
bool quadro_calib_stamps_equal(const std::vector<QuadroCalibFileStamp>& cached,
                               const std::vector<QuadroCalibFileStamp>& remote);

// force always downloads. Missing stamps download. Equal stamps skip the download.
// Remote stamps that are not in the cached include chain are ignored.
bool quadro_calib_needs_download(const QuadroCalibRecord& cached,
                                 const std::vector<QuadroCalibFileStamp>& remote,
                                 bool force);

bool quadro_calib_cache_load(const std::string& dev_id, QuadroCalibRecord& out);
void quadro_calib_cache_store(const QuadroCalibRecord& record);
void quadro_calib_cache_erase(const std::string& dev_id);

// One-time move of quadro_farm/<id>.profile into the per-printer record.
void quadro_calib_migrate_legacy(const std::string& dev_id);

void               quadro_calib_set_status(const QuadroCalibStatus& status);
QuadroCalibStatus  quadro_calib_get_status();

void                quadro_calib_set_timeouts(const QuadroCalibTimeouts& timeouts);
QuadroCalibTimeouts quadro_calib_get_timeouts();

void quadro_calib_remember_unreachable(const std::string& dev_id);
void quadro_calib_clear_unreachable(const std::string& dev_id);
bool quadro_calib_unreachable_remembered(const std::string& dev_id);

// Fingerprint of the profile that produced the current Farm G-code.
void        quadro_calib_set_slice_fingerprint(const std::string& dev_id, const std::string& fingerprint);
std::string quadro_calib_slice_fingerprint();
std::string quadro_calib_slice_dev_id();
void        quadro_calib_clear_slice_fingerprint();
bool        quadro_calib_slice_is_estimated();

// True when Farm G-code exists and the printer fingerprint is missing or different.
// An estimated slice stays blocked until a real calibration is sliced.
bool quadro_calib_export_blocked(const std::string& slice_fingerprint, const std::string& printer_fingerprint);

// Flat mesh and zero offsets, used only for estimated slicing.
QuadroMachineProfile quadro_calib_estimated_profile();

} // namespace Slic3r
