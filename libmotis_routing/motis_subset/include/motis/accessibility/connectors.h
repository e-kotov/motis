#pragma once

#include <chrono>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

#include "geo/latlng.h"

#include "osr/elevation_storage.h"
#include "osr/lookup.h"
#include "osr/platforms.h"
#include "osr/routing/profile.h"
#include "osr/ways.h"

#include "nigiri/timetable.h"
#include "nigiri/types.h"

#include "motis/match_platforms.h"
#include "motis/osr/parameters.h"
#include "motis/point_rtree.h"

namespace motis::accessibility {

// Lightweight decoupled routing environment: holds only nigiri + osr + rtree
// handles (zero motislib, web-server, motis-api, adr, tiles, ctx, yaml-cpp).
struct routing_env {
  nigiri::timetable const* tt_{nullptr};
  osr::ways const* w_{nullptr};
  osr::lookup const* l_{nullptr};
  osr::platforms const* pl_{nullptr};
  point_rtree<nigiri::location_idx_t> const* loc_tree_{nullptr};
  platform_matches_t const* matches_{nullptr};
  way_matches_storage const* way_matches_{nullptr};
  osr::elevation_storage const* elevations_{nullptr};
};

// Cooperative cancellation callback: return non-zero to abort cleanly.
using cancel_fn_t = int (*)(void*);

// Connector: point index, Nigiri location index, whole minutes.
struct connector {
  std::uint32_t point_;
  std::uint32_t stop_;
  std::uint16_t minutes_;
};

constexpr auto kMaxConnectorMinutes = 1440U;

// CSR index: for each key, list of (value, minutes).
struct csr {
  std::vector<std::uint32_t> begin_;
  std::vector<std::uint32_t> value_;
  std::vector<std::uint16_t> minutes_;

  static csr build(std::vector<connector> const& c,
                   std::size_t n_keys,
                   bool key_is_stop);

  void sort_by_minutes();

  std::size_t size() const { return value_.size(); }
  std::size_t bytes() const {
    return begin_.size() * sizeof(std::uint32_t) +
           value_.size() * sizeof(std::uint32_t) +
           minutes_.size() * sizeof(std::uint16_t);
  }
};

struct point_connector {
  std::uint32_t stop_;
  std::uint32_t minutes_;
};

struct deadline_exceeded : std::runtime_error {
  deadline_exceeded(std::size_t done, std::size_t total);
  std::size_t done_, total_;
};

struct operation_cancelled : std::runtime_error {
  operation_cancelled() : std::runtime_error{"operation cancelled"} {}
};

// Direct OSR stop-offset computation for a single coordinate (replaces
// motis::ep::routing::get_offsets for WALK/FOOT).
std::vector<nigiri::routing::offset> compute_walk_offsets(
    routing_env const& env,
    geo::latlng const& pos,
    osr::direction dir,
    std::chrono::seconds max,
    double max_matching_distance,
    osr_parameters const& params);

// Batch parallel walking connectors (access/egress) for a span of coordinates.
std::vector<std::vector<point_connector>> compute_connectors(
    routing_env const& env,
    std::span<geo::latlng const> points,
    osr::direction dir,
    std::chrono::seconds max,
    double max_matching_distance,
    osr_parameters const& params,
    unsigned n_threads,
    cancel_fn_t cancel_fn = nullptr,
    void* cancel_ud = nullptr);

// Direct OSR walks from `origin` to every destination within `radius_m`
// straight-line distance (replaces motis::ep::one_to_many_direct for WALK).
// If `dest_rtree` is provided, uses R-tree radius lookup; otherwise linear scan.
std::vector<std::pair<std::uint32_t, std::uint16_t>> compute_direct(
    routing_env const& env,
    geo::latlng const& origin,
    std::span<geo::latlng const> dests,
    point_rtree<std::uint32_t> const* dest_rtree,
    double max_seconds,
    double radius_m,
    double max_matching_distance,
    osr_parameters const& params);

}  // namespace motis::accessibility
