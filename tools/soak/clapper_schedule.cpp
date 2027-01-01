#include "clapper_schedule.h"

#include <charconv>
#include <cstdint>
#include <limits>
#include <utility>
#include <vector>

namespace exosnap::soak {

bool ParsePositiveInt64(const std::string& value, std::int64_t& parsed, std::string& error) {
    if (value.empty()) {
        error = "missing positive integer value";
        return false;
    }

    std::int64_t candidate = 0;
    const char* begin = value.data();
    const char* end = begin + value.size();
    const auto [next, ec] = std::from_chars(begin, end, candidate);
    if (ec == std::errc::result_out_of_range) {
        error = "integer value is out of range: " + value;
        return false;
    }
    if (ec != std::errc{} || next != end || candidate <= 0) {
        error = "expected a positive integer, got: " + value;
        return false;
    }

    parsed = candidate;
    return true;
}

bool BuildClapperSchedule(std::int64_t total_seconds, int marker_count, std::int64_t start_margin_seconds,
                          std::int64_t end_margin_seconds, ClapperSchedule& schedule, std::string& error) {
    if (total_seconds <= 0) {
        error = "clapper duration must be positive";
        return false;
    }
    // Two and three used to be the only counts, because the analysis differenced
    // the endpoints and a middle marker was only a plausibility check. The
    // analysis now fits every marker, and the uncertainty of the fitted drift is
    // set by the marker count alone -- a longer run determines the rate better
    // over a proportionally longer span and is no more certain about the total.
    // A budget that frame-accurate edges cannot carry at three markers is
    // reachable at nine; `cargo exo-dev av-sync-check` names the count it needs.
    if (marker_count < 2) {
        error = "clapper marker count must be at least 2";
        return false;
    }
    if (start_margin_seconds < 0 || end_margin_seconds < 0) {
        error = "clapper margins cannot be negative";
        return false;
    }
    if (start_margin_seconds > std::numeric_limits<std::int64_t>::max() - end_margin_seconds ||
        start_margin_seconds + end_margin_seconds >= total_seconds) {
        error = "clapper margins leave no measurable marker span";
        return false;
    }

    const std::int64_t first = start_margin_seconds;
    const std::int64_t last = total_seconds - end_margin_seconds;
    const std::int64_t span = last - first;
    const int intervals = marker_count - 1;
    if (span < intervals) {
        error = "clapper duration and margins do not produce strictly ordered markers";
        return false;
    }
    // Bound the schedule to 8 MiB even for an untrusted marker count.
    if (marker_count > 1'048'576) {
        error = "clapper marker count exceeds 1048576";
        return false;
    }

    std::vector<std::int64_t> markers;
    markers.reserve(static_cast<std::size_t>(marker_count));
    // Keep floor(span * i / intervals) exact without overflowing the product.
    for (int i = 0; i < marker_count; ++i)
        markers.push_back(first + (span / intervals) * i + (span % intervals) * i / intervals);

    schedule.total_seconds = total_seconds;
    schedule.marker_seconds = std::move(markers);
    return true;
}

} // namespace exosnap::soak
