#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace Slic3r {
namespace GUI {
namespace DeviceDashboard {

constexpr int64_t kPrinterLivenessIntervalMs     = 30000;
constexpr int     kPrinterLivenessMaxConcurrent  = 2;
constexpr int     kPrinterLivenessConnectTimeoutS = 2;
constexpr int     kPrinterLivenessTotalTimeoutS   = 3;

struct LivenessProbeTarget {
    std::string dev_id;
    int64_t     next_due_ms{0};
    bool        selected{false};
    bool        in_flight{false};
};

int64_t printer_liveness_phase_ms(size_t index, size_t count, int64_t interval_ms = kPrinterLivenessIntervalMs);

std::vector<std::string> printer_liveness_due_requests(int64_t                             now_ms,
                                                       bool                                surfaces_visible,
                                                       int                                 in_flight_count,
                                                       const std::vector<LivenessProbeTarget> &targets,
                                                       int max_concurrent = kPrinterLivenessMaxConcurrent);

} // namespace DeviceDashboard
} // namespace GUI
} // namespace Slic3r
