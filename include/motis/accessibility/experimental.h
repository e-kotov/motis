#pragma once

// Experimental rules of the accessibility search (off by default; see
// tools/accessibility/README.md, "Experimental rules"). Everything here is
// compiled into the library motis-accessibility-experimental
// (src/experimental), which the executables link after motislib, so that the
// stock search, its per-origin loops and the shared template code they use are
// compiled and linked exactly as without the rules.

#include <chrono>
#include <cstdint>
#include <span>
#include <utility>
#include <vector>

#include "net/web_server/query_router.h"

#include "geo/latlng.h"

#include "nigiri/routing/query.h"
#include "nigiri/timetable.h"

#include "motis/accessibility/connectors.h"
#include "motis/accessibility/search.h"

namespace motis::accessibility {

// ------------------------------------------------- boardSlack60
// A vehicle is boardable only if it departs more than 60 s after the ready
// time (R5's MINIMUM_BOARD_WAIT_SEC test, departure > ready + 60 s). Ready
// times are whole minutes (the floor of the exact time), so in minutes this
// is departure >= ready + 2: Nigiri's BoardSlack = 2. It applies at every
// boarding (after the access walk, a same-stop transfer or a footpath); the
// stored arrivals, MOTIS's transfers, same-stop minimum and footpaths are
// unchanged.
constexpr auto kBoardSlackMinutes = std::uint8_t{2U};

// route_origin with the boardSlack60 rule (no statistics). Needs
// s.reuse_state_ or s.range_, and no journeys.
void route_origin_board_slack(nigiri::timetable const&,
                              search_settings const&,
                              std::span<nigiri::routing::offset const> starts,
                              std::span<std::uint32_t const> direct_dest,
                              std::span<std::uint16_t const> direct_minutes,
                              csr const& egress,
                              std::uint32_t n_dests,
                              search_worker<std::uint8_t>&,
                              search_timers&);
void route_origin_board_slack(nigiri::timetable const&,
                              search_settings const&,
                              std::span<nigiri::routing::offset const> starts,
                              std::span<std::uint32_t const> direct_dest,
                              std::span<std::uint16_t const> direct_minutes,
                              csr const& egress,
                              std::uint32_t n_dests,
                              search_worker<std::uint16_t>&,
                              search_timers&);

// ------------------------------------------------- floorWalks
// A walk of `seconds` costs floor(seconds / 60) whole minutes (the stock cost
// is the rounded-up minutes). Which walks exist does not change: they are
// admitted by the stock rule.
constexpr std::uint32_t floor_walk_minutes(std::int64_t const seconds) {
  return static_cast<std::uint32_t>(seconds / 60);
}

// compute_connectors with the exact osr street duration in seconds instead of
// whole minutes: the same rows (per point and location the shortest walk;
// WALK only; coordinate points only).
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

namespace motis::ep {

struct accessibility_ep;

// Server dispatch for POST /api/experimental/accessibility: routes requests
// without active `experimentalRules` directly to accessibility_ep::compute
// without touching src/endpoints/accessibility.cc.
net::reply dispatch_accessibility_compute(accessibility_ep const&,
                                          net::route_request const&);

}  // namespace motis::ep
