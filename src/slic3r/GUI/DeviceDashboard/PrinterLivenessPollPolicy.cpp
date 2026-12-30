#include "slic3r/GUI/DeviceDashboard/PrinterLivenessPollPolicy.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace Slic3r {
namespace GUI {
namespace DeviceDashboard {

int64_t printer_liveness_phase_ms(size_t index, size_t count, int64_t interval_ms)
{
    if (count == 0 || interval_ms <= 0)
        return 0;
    return static_cast<int64_t>(index) * interval_ms / static_cast<int64_t>(count);
}

std::vector<std::string> printer_liveness_due_requests(int64_t                             now_ms,
                                                       bool                                surfaces_visible,
                                                       int                                 in_flight_count,
                                                       const std::vector<LivenessProbeTarget> &targets,
                                                       int max_concurrent)
{
    std::vector<std::string> due;
    if (!surfaces_visible || max_concurrent <= 0)
        return due;

    int slots = max_concurrent - in_flight_count;
    if (slots <= 0)
        return due;

    for (const LivenessProbeTarget &target : targets) {
        if (slots <= 0)
            break;
        if (target.selected || target.in_flight || target.dev_id.empty())
            continue;
        if (now_ms < target.next_due_ms)
            continue;
        due.push_back(target.dev_id);
        --slots;
    }
    return due;
}

} // namespace DeviceDashboard
} // namespace GUI
} // namespace Slic3r
