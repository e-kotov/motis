#pragma once

#include <chrono>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

#include "geo/latlng.h"

#include "osr/routing/profile.h"

#include "motis/osr/parameters.h"
#include "motis/place.h"

namespace motis::ep {
struct routing;
}  // namespace motis::ep

namespace motis::accessibility {

// Connector: point index, Nigiri location index, whole minutes.
struct connector {
  std::uint32_t point_;
  std::uint32_t stop_;
  std::uint16_t minutes_;
};

// Connector durations above one day are rejected wherever connectors enter a
// search: they are narrowed to Nigiri's signed 16-bit minutes and added to
// arrivals, where larger values could wrap negative.
constexpr auto kMaxConnectorMinutes = 1440U;

// CSR index: for each key, list of (value, minutes).
struct csr {
  std::vector<std::uint32_t> begin_;
  std::vector<std::uint32_t> value_;
  std::vector<std::uint16_t> minutes_;

  static csr build(std::vector<connector> const& c,
                   std::size_t n_keys,
                   bool key_is_stop);

  // Orders each key's entries by minutes, keeping their previous order within
  // one minute (a stable counting sort, linear in the entries). Within one key
  // the order of entries does not change any result of the egress loop: all
  // entries of a stop share its arrival and transfer count, so each
  // destination keeps the minimum over that stop's entries either way. Sorted
  // entries let the loop stop at the first one beyond the travel-time cap.
  void sort_by_minutes();

  std::size_t size() const { return value_.size(); }
  std::size_t bytes() const {
    return begin_.size() * sizeof(std::uint32_t) +
           value_.size() * sizeof(std::uint32_t) +
           minutes_.size() * sizeof(std::uint16_t);
  }
};

// One walking connector of a point: Nigiri location and whole minutes as
// returned by motis::ep::routing::get_offsets.
struct point_connector {
  std::uint32_t stop_;
  std::uint32_t minutes_;
};

// Walking connectors of each point to the timetable: stock
// motis::ep::routing::get_offsets (WALK, FOOT, no elevation costs) in the given
// direction (forward = access, backward = egress, as the stock one-to-many
// endpoint), at most `max` long. Per point the entries are ordered by
// location index and hold the fastest offset per location. Runs on `n_threads`
// threads (the calling thread when 1). Each thread checks `deadline` before
// each point; if it has passed, no further point is started and
// deadline_exceeded is thrown once the started points are done.
struct deadline_exceeded : std::runtime_error {
  deadline_exceeded(std::size_t done, std::size_t total);
  std::size_t done_, total_;
};

std::vector<std::vector<point_connector>> compute_connectors(
    ep::routing const&,
    std::span<place_t const> points,
    osr::direction,
    std::chrono::seconds max,
    double max_matching_distance,
    osr_parameters const&,
    unsigned n_threads,
    std::chrono::steady_clock::time_point deadline =
        std::chrono::steady_clock::time_point::max());

// The same connectors with the exact osr street duration in seconds instead
// of whole minutes (per location the shortest; WALK only). Used by the
// experimental floorWalks rule and `connectors --seconds`.
struct point_connector_seconds {
  std::uint32_t stop_;
  std::int64_t seconds_;
};

std::vector<std::vector<point_connector_seconds>> compute_connector_seconds(
    ep::routing const&,
    std::span<place_t const> points,
    osr::direction,
    std::chrono::seconds max,
    double max_matching_distance,
    osr_parameters const&,
    unsigned n_threads,
    std::chrono::steady_clock::time_point deadline =
        std::chrono::steady_clock::time_point::max());

// Experimental floorWalks rule: a walk of `seconds` costs floor(seconds / 60)
// whole minutes (the stock cost is the rounded-up minutes). Which walks exist
// does not change: they are admitted by the stock rule.
constexpr std::uint32_t floor_walk_minutes(std::int64_t const seconds) {
  return static_cast<std::uint32_t>(seconds / 60);
}

// Direct walks from `origin` to every destination within `radius_m`
// straight-line distance: stock motis::ep::one_to_many_direct (WALK, FOOT),
// durations rounded up to whole minutes. Returns (destination, minutes) in
// destination order for the destinations reached within `max_seconds`.
std::vector<std::pair<std::uint32_t, std::uint16_t>> compute_direct(
    ep::routing const&,
    geo::latlng const& origin,
    std::span<geo::latlng const> dests,
    double max_seconds,
    double radius_m,
    double max_matching_distance,
    osr_parameters const&);

// compute_direct with the exact osr duration in whole seconds (truncated) of
// the same walks instead of the rounded-up minutes.
std::vector<std::pair<std::uint32_t, std::int64_t>> compute_direct_seconds(
    ep::routing const&,
    geo::latlng const& origin,
    std::span<geo::latlng const> dests,
    double max_seconds,
    double radius_m,
    double max_matching_distance,
    osr_parameters const&);

}  // namespace motis::accessibility
