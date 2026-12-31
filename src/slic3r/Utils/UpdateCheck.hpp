#pragma once

#include <string>
#include <vector>

namespace Slic3r {

struct UpdateCheckRelease {
    std::string tag_name;
    bool        prerelease = false;
    std::string html_url;
    std::string body;
};

struct UpdateCheckResult {
    bool        has_update = false;
    bool        prerelease = false;
    std::string version_str;
    std::string url;
    std::string description;
};

// Compare GitHub release tags against the running app version.
// A leading "v" on a tag is ignored. When check_stable_only is true, only
// non-prerelease tags are considered. has_update is true only when the chosen
// tag is strictly newer than current_version.
UpdateCheckResult evaluate_update_check(const std::string& current_version,
                                        const std::vector<UpdateCheckRelease>& releases,
                                        bool check_stable_only);

} // namespace Slic3r
