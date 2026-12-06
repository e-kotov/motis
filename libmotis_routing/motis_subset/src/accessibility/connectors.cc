#include "motis/accessibility/connectors.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <thread>

#include "fmt/core.h"

#include "geo/latlng.h"

#include "utl/to_vec.h"
#include "utl/zip.h"

#include "osr/location.h"
#include "osr/routing/route.h"

#include "nigiri/routing/query.h"

#include "motis/get_loc.h"
#include "motis/get_stops_with_traffic.h"
#include "motis/osr/max_distance.h"

namespace n = nigiri;

namespace motis::accessibility {

namespace {

osr::location stop_osr_loc(routing_env const& env, n::location_idx_t const l) {
  if (env.matches_ != nullptr && env.pl_ != nullptr &&
      to_idx(l) < env.matches_->size()) {
    return get_loc(*env.tt_, *env.w_, *env.pl_, *env.matches_, l);
  }
  return osr::location{env.tt_->locations_.coordinates_[l], osr::level_t{0.F}};
}

}  // namespace

csr csr::build(std::vector<connector> const& c,
               std::size_t const n_keys,
               bool const key_is_stop) {
  auto r = csr{};
  r.begin_.assign(n_keys + 1U, 0U);
  for (auto const& x : c) {
    auto const k = key_is_stop ? x.stop_ : x.point_;
    if (k >= n_keys) {
      throw std::runtime_error(
          fmt::format("connector key {} >= {}", k, n_keys));
    }
    ++r.begin_[k + 1U];
  }
  for (auto i = 0U; i != n_keys; ++i) {
    r.begin_[i + 1U] += r.begin_[i];
  }
  r.value_.resize(c.size());
  r.minutes_.resize(c.size());
  auto pos = std::vector<std::uint32_t>(r.begin_.begin(), r.begin_.end() - 1);
  for (auto const& x : c) {
    auto const k = key_is_stop ? x.stop_ : x.point_;
    auto const v = key_is_stop ? x.point_ : x.stop_;
    r.value_[pos[k]] = v;
    r.minutes_[pos[k]] = x.minutes_;
    ++pos[k];
  }
  return r;
}

void csr::sort_by_minutes() {
  auto count = std::vector<std::uint32_t>{};
  auto tmp_v = std::vector<std::uint32_t>{};
  auto tmp_m = std::vector<std::uint16_t>{};
  for (auto k = std::size_t{0U}; k + 1U < begin_.size(); ++k) {
    auto const b = begin_[k];
    auto const e = begin_[k + 1U];
    if (std::is_sorted(begin(minutes_) + b, begin(minutes_) + e)) {
      continue;
    }
    auto const max_m =
        *std::max_element(begin(minutes_) + b, begin(minutes_) + e);
    count.assign(static_cast<std::size_t>(max_m) + 2U, 0U);
    for (auto j = b; j != e; ++j) {
      ++count[minutes_[j] + 1U];
    }
    for (auto m = std::size_t{1U}; m < count.size(); ++m) {
      count[m] += count[m - 1U];
    }
    tmp_v.resize(e - b);
    tmp_m.resize(e - b);
    for (auto j = b; j != e; ++j) {
      auto const pos = count[minutes_[j]]++;
      tmp_v[pos] = value_[j];
      tmp_m[pos] = minutes_[j];
    }
    std::copy(begin(tmp_v), end(tmp_v), begin(value_) + b);
    std::copy(begin(tmp_m), end(tmp_m), begin(minutes_) + b);
  }
}

deadline_exceeded::deadline_exceeded(std::size_t const done,
                                     std::size_t const total)
    : std::runtime_error{fmt::format(
          "deadline passed after {} of {} points", done, total)},
      done_{done},
      total_{total} {}

std::vector<n::routing::offset> compute_walk_offsets(
    routing_env const& env,
    geo::latlng const& pos_ll,
    osr::direction const dir,
    std::chrono::seconds const max,
    double const max_matching_distance,
    osr_parameters const& osr_params) {
  auto offsets = std::vector<n::routing::offset>{};
  if (env.tt_ == nullptr || env.w_ == nullptr || env.l_ == nullptr ||
      env.loc_tree_ == nullptr) {
    return offsets;
  }

  constexpr auto profile = osr::search_profile::kFoot;
  auto const pos = osr::location{pos_ll, osr::kNoLevel};
  auto const max_dist = get_max_distance(profile, osr_params, max);
  auto const near_stops =
      get_stops_with_traffic(*env.tt_, nullptr, *env.loc_tree_, pos, max_dist);
  if (near_stops.empty()) {
    return offsets;
  }

  auto const near_stop_locations = utl::to_vec(
      near_stops,
      [&](n::location_idx_t const l) { return stop_osr_loc(env, l); });

  auto const params = to_profile_parameters(profile, osr_params);
  auto pos_match = osr::match_result{};
  env.l_->match(params, pos, false, dir, max_matching_distance, nullptr,
                profile, {}, pos_match);

  auto const near_stop_matches = get_reverse_platform_way_matches(
      *env.l_, env.way_matches_, profile, near_stops, near_stop_locations, dir,
      max_matching_distance);

  auto state = osr::route_one_to_many(
      params, *env.w_, *env.l_, profile, pos, near_stop_locations,
      pos_match[osr::match_idx_t{0U}], near_stop_matches, max, dir, nullptr,
      nullptr, env.elevations_);
  auto const& paths = state->results();

  constexpr auto mode = n::routing::transport_mode_t::payload_t{
      static_cast<std::uint16_t>(osr::search_profile::kFoot)};
  offsets.reserve(near_stops.size());
  for (auto const [p, l] : utl::zip(paths, near_stops)) {
    if (p.has_value()) {
      offsets.emplace_back(
          l,
          n::duration_t{
              static_cast<unsigned>(std::ceil(p->duration_.count() / 60.0))},
          mode);
    }
  }
  return offsets;
}

std::vector<std::vector<point_connector>> compute_connectors(
    routing_env const& env,
    std::span<geo::latlng const> points,
    osr::direction const dir,
    std::chrono::seconds const max,
    double const max_matching_distance,
    osr_parameters const& params,
    unsigned const n_threads,
    cancel_fn_t const cancel_fn,
    void* const cancel_ud) {
  auto results = std::vector<std::vector<n::routing::offset>>(points.size());
  auto next = std::atomic_size_t{0U};
  auto cancelled = std::atomic_bool{false};

  auto worker = [&]() {
    for (auto i = next++; i < points.size(); i = next++) {
      if (cancelled.load(std::memory_order_relaxed)) {
        break;
      }
      if (cancel_fn != nullptr && cancel_fn(cancel_ud) != 0) {
        cancelled.store(true, std::memory_order_relaxed);
        break;
      }
      results[i] = compute_walk_offsets(env, points[i], dir, max,
                                        max_matching_distance, params);
    }
  };

  if (n_threads <= 1U || points.size() <= 1U) {
    worker();
  } else {
    auto const k = std::min<std::size_t>(n_threads, points.size());
    auto threads = std::vector<std::thread>{};
    threads.reserve(k);
    for (auto i = std::size_t{0U}; i != k; ++i) {
      threads.emplace_back(worker);
    }
    for (auto& th : threads) {
      th.join();
    }
  }

  if (cancelled.load()) {
    throw operation_cancelled{};
  }

  auto out = std::vector<std::vector<point_connector>>(points.size());
  for (auto i = std::size_t{0U}; i != points.size(); ++i) {
    auto& sorted = results[i];
    std::sort(begin(sorted), end(sorted), [](auto const& x, auto const& y) {
      return std::pair{to_idx(x.target()), x.duration()} <
             std::pair{to_idx(y.target()), y.duration()};
    });
    auto last = std::numeric_limits<std::uint32_t>::max();
    for (auto const& o : sorted) {
      if (to_idx(o.target()) == last) {
        continue;
      }
      last = to_idx(o.target());
      out[i].push_back({to_idx(o.target()),
                        static_cast<std::uint32_t>(o.duration().count())});
    }
  }
  return out;
}

std::vector<std::pair<std::uint32_t, std::uint16_t>> compute_direct(
    routing_env const& env,
    geo::latlng const& origin,
    std::span<geo::latlng const> dests,
    point_rtree<std::uint32_t> const* const dest_rtree,
    double const max_seconds,
    double const radius_m,
    double const max_matching_distance,
    osr_parameters const& params) {
  auto out = std::vector<std::pair<std::uint32_t, std::uint16_t>>{};
  if (env.w_ == nullptr || env.l_ == nullptr || dests.empty()) {
    return out;
  }

  auto cand = std::vector<std::uint32_t>{};
  auto many = std::vector<osr::location>{};
  if (dest_rtree != nullptr) {
    dest_rtree->in_radius(origin, radius_m + 1.0, [&](std::uint32_t const j) {
      if (j < dests.size() && geo::distance(origin, dests[j]) <= radius_m) {
        cand.push_back(j);
      }
    });
    std::sort(begin(cand), end(cand));
    many.reserve(cand.size());
    for (auto const j : cand) {
      many.push_back(osr::location{dests[j], osr::kNoLevel});
    }
  } else {
    for (auto j = std::uint32_t{0U}; j != dests.size(); ++j) {
      if (geo::distance(origin, dests[j]) <= radius_m) {
        cand.push_back(j);
        many.push_back(osr::location{dests[j], osr::kNoLevel});
      }
    }
  }
  if (many.empty()) {
    return out;
  }

  constexpr auto profile = osr::search_profile::kFoot;
  auto const paths = osr::route(
      to_profile_parameters(profile, params), *env.w_, *env.l_, profile,
      osr::location{origin, osr::kNoLevel}, many,
      std::chrono::seconds{static_cast<std::chrono::seconds::rep>(max_seconds)},
      osr::direction::kForward, max_matching_distance, nullptr, nullptr,
      env.elevations_, [](auto&&) { return false; });

  out.reserve(paths.size());
  for (auto k = std::size_t{0U}; k != paths.size(); ++k) {
    if (paths[k].has_value()) {
      out.emplace_back(
          cand[k],
          static_cast<std::uint16_t>(
              std::ceil(static_cast<double>(paths[k]->duration_.count()) /
                        60.0)));
    }
  }
  return out;
}

}  // namespace motis::accessibility
