#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>
#include <utility>
#include <vector>

#include "geo/constants.h"
#include "geo/latlng.h"

namespace motis::accessibility {

// Longitude can only increase the spherical distance above the latitude gap.
// The rounded-down scale and padding make the latitude window conservative.
// The original distance calculation still decides inclusion at the boundary.
class direct_candidate_index {
public:
  direct_candidate_index(std::vector<geo::latlng> const& destinations,
                         double const radius)
      : destinations_{destinations},
        radius_{radius},
        latitude_radius_{radius / 111000.0 + 1e-6} {
    static_assert(111000.0 < geo::kApproxDistanceLatDegrees);
    if (!(radius_ >= 0.0) || latitude_radius_ >= 180.0 ||
        !std::ranges::all_of(destinations_, indexable)) {
      return;
    }
    by_latitude_.reserve(destinations_.size());
    for (auto i = std::size_t{0U}; i < destinations_.size(); ++i) {
      by_latitude_.emplace_back(destinations_[i].lat_, i);
    }
    std::sort(begin(by_latitude_), end(by_latitude_));
  }

  std::vector<std::size_t> select(geo::latlng const& origin) const {
    auto result = std::vector<std::size_t>{};
    if (!(radius_ >= 0.0)) {
      return result;
    }
    auto const add = [&](std::size_t const i) {
      if (geo::distance(origin, destinations_[i]) <= radius_) {
        result.push_back(i);
      }
    };
    if (by_latitude_.empty() || !indexable(origin)) {
      // Preserve the existing distance test for coordinates outside the index
      // domain and for radii with no useful latitude bound.
      for (auto i = std::size_t{0U}; i < destinations_.size(); ++i) {
        add(i);
      }
      return result;
    }
    auto const first = std::lower_bound(
        begin(by_latitude_), end(by_latitude_),
        std::pair{origin.lat_ - latitude_radius_, std::size_t{0U}});
    auto const last = std::upper_bound(
        first, end(by_latitude_),
        std::pair{origin.lat_ + latitude_radius_,
                  std::numeric_limits<std::size_t>::max()});
    for (auto i = first; i != last; ++i) {
      add(i->second);
    }
    // The walking search and CSV consume destinations in input order.
    std::sort(begin(result), end(result));
    return result;
  }

private:
  static bool indexable(geo::latlng const& point) {
    return std::abs(point.lat_) <= 90.0 && std::abs(point.lng_) <= 180.0;
  }

  std::vector<geo::latlng> const& destinations_;
  double const radius_;
  double const latitude_radius_;
  std::vector<std::pair<double, std::size_t>> by_latitude_;
};

}  // namespace motis::accessibility
