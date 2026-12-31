#include "UpdateCheck.hpp"

#include "libslic3r/Semver.hpp"

#include <boost/optional.hpp>

#include <regex>
#include <string>
#include <vector>

namespace Slic3r {
namespace {

Semver parse_update_version(const std::string& raw)
{
    std::string tag = raw;
    if (!tag.empty() && tag.front() == 'v')
        tag.erase(0, 1);

    static const std::regex matcher("[0-9]+\\.[0-9]+(\\.[0-9]+)*(-[A-Za-z0-9]+)?(\\+[A-Za-z0-9]+)?");
    std::smatch match;
    if (!std::regex_match(tag, match, matcher))
        return Semver::invalid();

    const boost::optional<Semver> version = Semver::parse(match[0]);
    if (version.has_value())
        return *version;
    return Semver::invalid();
}

} // namespace

UpdateCheckResult evaluate_update_check(const std::string& current_version,
                                        const std::vector<UpdateCheckRelease>& releases,
                                        bool check_stable_only)
{
    UpdateCheckResult result;
    const Semver current = parse_update_version(current_version);

    Semver      best_pre(0, 0, 0);
    Semver      best_release(0, 0, 0);
    bool        best_pre_valid = false;
    bool        best_release_valid = false;
    std::string best_pre_url;
    std::string best_release_url;
    std::string best_pre_content;
    std::string best_release_content;

    for (const UpdateCheckRelease& release : releases) {
        const Semver tag_version = parse_update_version(release.tag_name);
        if (!tag_version.valid())
            continue;

        if (release.prerelease) {
            if (!best_pre_valid || best_pre < tag_version) {
                best_pre         = tag_version;
                best_pre_url     = release.html_url;
                best_pre_content = release.body;
                best_pre_valid   = true;
            }
        } else {
            if (!best_release_valid || best_release < tag_version) {
                best_release         = tag_version;
                best_release_url     = release.html_url;
                best_release_content = release.body;
                best_release_valid   = true;
            }
        }
    }

    if (!best_release_valid && !best_pre_valid)
        return result;

    if (best_pre_valid && best_release_valid && best_pre < best_release) {
        best_pre         = best_release;
        best_pre_url     = best_release_url;
        best_pre_content = best_release_content;
        best_pre_valid   = true;
    }

    const bool    prefer_release = check_stable_only || !best_pre_valid;
    const Semver& chosen         = prefer_release ? best_release : best_pre;
    const bool    chosen_valid   = prefer_release ? best_release_valid : best_pre_valid;
    if (!chosen_valid)
        return result;

    if (current.valid() && chosen <= current)
        return result;

    result.has_update  = true;
    result.prerelease  = !prefer_release;
    result.version_str = chosen.to_string_sf();
    result.url         = prefer_release ? best_release_url : best_pre_url;
    result.description = prefer_release ? best_release_content : best_pre_content;
    return result;
}

} // namespace Slic3r
