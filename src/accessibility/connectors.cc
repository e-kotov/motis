#include "motis/accessibility/connectors.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <map>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <type_traits>
#include <variant>

#include "fmt/core.h"

#include "geo/latlng.h"

#include "net/too_many_exception.h"
#include "utl/verify.h"

#include "osr/location.h"
#include "osr/routing/route.h"

#include "motis/config.h"

#include "motis-api/motis-api.h"
#include "motis/endpoints/one_to_many.h"
#include "motis/endpoints/routing.h"
#include "motis/gbfs/routing_data.h"
#include "motis/osr/mode_to_profile.h"
#include "motis/osr/one_to_many_searches.h"
#include "motis/rental_options.h"

namespace n = nigiri;

namespace motis::accessibility {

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

namespace {

// Test hook for the correctness checks only (unset in normal use):
//   segments      street segments only, forgetting the partial end segments;
//   zero-approach no point-to-street stretch;
//   wrong-end     each query position paired with the other end's projection.
enum class fault_t { kNone, kSegments, kZeroApproach, kWrongEnd };

fault_t get_fault() {
  auto const* v = std::getenv("MOTIS_ACC_WALK_METRES_FAULT");
  if (v == nullptr) {
    return fault_t::kNone;
  }
  auto const s = std::string_view{v};
  return s == "zero-approach" ? fault_t::kZeroApproach
         : s == "wrong-end"   ? fault_t::kWrongEnd
                              : fault_t::kSegments;
}

}  // namespace

walk_length path_length(osr::path const& p,
                        geo::latlng const& from,
                        geo::latlng const& to,
                        osr::direction const dir,
                        bool const with_approach) {
  static auto const fault = get_fault();
  auto out = walk_length{.network_m_ = p.dist_};
  if (fault == fault_t::kSegments) {
    out.network_m_ = 0.0;
    for (auto const& s : p.segments_) {
      if (s.way_ != osr::way_idx_t::invalid()) {
        out.network_m_ += s.dist_;
      }
    }
  }
  if (!with_approach || fault == fault_t::kZeroApproach ||
      p.segments_.empty() || p.segments_.front().polyline_.empty() ||
      p.segments_.back().polyline_.empty()) {
    return out;
  }
  // OSR orders a path in travel direction: from `from` to `to` for a forward
  // search, from `to` to `from` for a backward one (osr reconstruct,
  // same_stretch_path, try_direct). Its first polyline point is then the
  // projection of the start position onto its matched way, its last point
  // that of the end position (get_node_candidate_path starts at the
  // projection; the same-way stretch runs projection to projection; the short
  // direct path is position to position).
  auto const fwd = dir == osr::direction::kForward;
  auto const& start = fwd ? from : to;
  auto const& end = fwd ? to : from;
  auto const& first = p.segments_.front().polyline_.front();
  auto const& last = p.segments_.back().polyline_.back();
  out.approach_m_ = fault == fault_t::kWrongEnd
                        ? geo::distance(start, last) + geo::distance(end, first)
                        : geo::distance(start, first) + geo::distance(end, last);
  return out;
}

std::vector<std::vector<point_connector>> compute_connectors(
    ep::routing const& r,
    std::span<place_t const> points,
    osr::direction const dir,
    std::chrono::seconds const max,
    double const max_matching_distance,
    osr_parameters const& params,
    unsigned const n_threads,
    std::chrono::steady_clock::time_point const deadline,
    std::vector<std::vector<walk_length>>* const lengths,
    bool const with_approach) {
  auto results = std::vector<std::vector<n::routing::offset>>(points.size());
  auto raw_lengths = std::vector<std::vector<walk_length>>(
      lengths != nullptr ? points.size() : 0U);
  auto n_walks =
      std::vector<std::size_t>(lengths != nullptr ? points.size() : 0U);
  auto next = std::atomic_size_t{0U};
  auto done = std::atomic_size_t{0U};
  auto late = std::atomic_bool{false};
  auto const check = deadline != std::chrono::steady_clock::time_point::max();
  auto worker = [&]() {
    auto gbfs_rd = gbfs::gbfs_routing_data{r.w_, r.l_, std::atomic_load(&r.gbfs_)};
    auto stats = std::map<std::string, std::uint64_t>{};
    for (auto i = next++; i < points.size(); i = next++) {
      if (check && std::chrono::steady_clock::now() >= deadline) {
        late = true;
        break;
      }
      if (check) {
        ++done;
      }
      if (lengths == nullptr) {
        results[i] = r.get_offsets(
            nullptr, points[i], dir, {api::ModeEnum::WALK}, rental_options{},
            params, api::PedestrianProfileEnum::FOOT,
            api::ElevationCostsEnum::NONE, max, max_matching_distance, gbfs_rd,
            stats);
        continue;
      }
      // Keep the point's searches, then rebuild the path to each returned
      // location from them. The searches are dropped with `side` before the
      // next point.
      auto side = one_to_many_side{};
      results[i] = r.get_offsets(
          nullptr, points[i], dir, {api::ModeEnum::WALK}, rental_options{},
          params, api::PedestrianProfileEnum::FOOT,
          api::ElevationCostsEnum::NONE, max, max_matching_distance, gbfs_rd,
          stats, &side);
      auto const point_pos = std::visit(
          [&](auto const& x) -> geo::latlng {
            if constexpr (std::is_same_v<std::decay_t<decltype(x)>,
                                         osr::location>) {
              return x.pos_;
            } else {
              return r.tt_->locations_.coordinates_[x.l_];
            }
          },
          points[i]);
      // get_offsets returns the walking offsets first, one per location the
      // walk reached (the entries of the searches' dest_idx_), and then, for a
      // tt_location start, zero-cost offsets to equivalent / meta stops. A
      // location can be in both groups; the walk's path must only be attached
      // to the walking offset.
      auto n_walk = std::size_t{0U};
      for (auto const& s : side.searches_) {
        n_walk += s.dest_idx_.size();
      }
      if (n_walk > results[i].size()) {
        throw std::runtime_error(
            fmt::format("point {}: {} walks but {} offsets", i, n_walk,
                        results[i].size()));
      }
      n_walks[i] = n_walk;
      auto& li = raw_lengths[i];
      li.reserve(results[i].size());
      for (auto k = std::size_t{0U}; k != results[i].size(); ++k) {
        auto const& o = results[i][k];
        if (k >= n_walk) {
          if (o.duration().count() != 0) {
            throw std::runtime_error(fmt::format(
                "point {}: non-walking offset to location {} with {} min", i,
                to_idx(o.target()), o.duration().count()));
          }
          li.push_back(walk_length{});
          continue;
        }
        auto const target = o.target();
        auto found = false;
        for (auto& s : side.searches_) {
          auto const it = s.dest_idx_.find(target);
          if (it == end(s.dest_idx_)) {
            continue;
          }
          auto const p = s.state_->reconstruct(*r.w_, *r.l_, it->second, nullptr);
          if (!p.has_value()) {
            throw std::runtime_error(fmt::format(
                "point {}: no path to reconstruct for location {}", i,
                to_idx(target)));
          }
          // Provenance: the rebuilt path must be the one whose duration gave
          // this offset's minutes (as in get_offsets).
          auto const minutes = static_cast<std::int64_t>(std::ceil(
              static_cast<double>(p->duration_.count()) / 60.0));
          if (minutes != o.duration().count()) {
            throw std::runtime_error(fmt::format(
                "point {}: location {}: rebuilt path gives {} min, offset {}",
                i, to_idx(target), minutes, o.duration().count()));
          }
          li.push_back(path_length(*p, point_pos,
                                   r.tt_->locations_.coordinates_[target], dir,
                                   with_approach));
          found = true;
          break;
        }
        if (!found) {
          throw std::runtime_error(fmt::format(
              "point {}: walking offset to location {} without a search", i,
              to_idx(target)));
        }
      }
    }
  };
  if (n_threads <= 1U) {
    worker();
  } else {
    auto threads = std::vector<std::thread>{};
    for (auto i = 0U; i != n_threads; ++i) {
      threads.emplace_back(worker);
    }
    for (auto& th : threads) {
      th.join();
    }
  }
  if (late) {
    throw deadline_exceeded{done.load(), points.size()};
  }
  auto out = std::vector<std::vector<point_connector>>(points.size());
  if (lengths != nullptr) {
    lengths->assign(points.size(), {});
  }
  for (auto i = 0U; i != points.size(); ++i) {
    auto& sorted = results[i];
    if (lengths == nullptr) {
      std::sort(begin(sorted), end(sorted), [](auto const& x, auto const& y) {
        return std::pair{to_idx(x.target()), x.duration()} <
               std::pair{to_idx(y.target()), y.duration()};
      });
      auto last = std::numeric_limits<std::uint32_t>::max();
      for (auto const& o : sorted) {
        if (to_idx(o.target()) == last) {
          continue;  // keep the fastest duplicate
        }
        last = to_idx(o.target());
        out[i].push_back({to_idx(o.target()),
                          static_cast<std::uint32_t>(o.duration().count())});
      }
      continue;
    }
    // Same order and selection through an index permutation, carrying each
    // offset's walk length along. Equal (target, minutes) keys put a zero-cost
    // equivalent-stop offset (index >= n_walk) before a walk that also takes
    // zero minutes, so the location is reached without walking and keeps zero
    // metres; the table's (target, minutes) are the same either way.
    auto const n_walk = n_walks[i];
    auto idx = std::vector<std::uint32_t>(sorted.size());
    for (auto k = 0U; k != idx.size(); ++k) {
      idx[k] = k;
    }
    std::sort(begin(idx), end(idx), [&](auto const x, auto const y) {
      return std::tuple{to_idx(sorted[x].target()), sorted[x].duration(),
                        x < n_walk, x} <
             std::tuple{to_idx(sorted[y].target()), sorted[y].duration(),
                        y < n_walk, y};
    });
    auto last = std::numeric_limits<std::uint32_t>::max();
    for (auto const k : idx) {
      auto const& o = sorted[k];
      if (to_idx(o.target()) == last) {
        continue;  // keep the fastest duplicate
      }
      last = to_idx(o.target());
      out[i].push_back({to_idx(o.target()),
                        static_cast<std::uint32_t>(o.duration().count())});
      (*lengths)[i].push_back(raw_lengths[i][k]);
    }
  }
  return out;
}

std::vector<std::pair<std::uint32_t, std::uint16_t>> compute_direct(
    ep::routing const& r,
    geo::latlng const& origin,
    std::span<geo::latlng const> dests,
    double const max_seconds,
    double const radius_m,
    double const max_matching_distance,
    osr_parameters const& params) {
  auto out = std::vector<std::pair<std::uint32_t, std::uint16_t>>{};
  auto cand = std::vector<std::uint32_t>{};
  auto many = std::vector<osr::location>{};
  for (auto j = 0U; j != dests.size(); ++j) {
    if (geo::distance(origin, dests[j]) <= radius_m) {
      cand.push_back(j);
      many.push_back(osr::location{dests[j], osr::kNoLevel});
    }
  }
  if (many.empty()) {
    return out;
  }
  auto const res = ep::one_to_many_direct(
      r.config_, *r.w_, *r.l_, api::ModeEnum::WALK,
      osr::location{origin, osr::kNoLevel}, many, max_seconds,
      max_matching_distance, osr::direction::kForward, params,
      api::PedestrianProfileEnum::FOOT, api::ElevationCostsEnum::NONE,
      r.elevations_, false);
  for (auto k = 0U; k != res.size(); ++k) {
    if (res[k].duration_.has_value()) {
      out.emplace_back(cand[k], static_cast<std::uint16_t>(
                                    std::ceil(*res[k].duration_ / 60.0)));
    }
  }
  return out;
}

std::vector<std::pair<std::uint32_t, std::uint16_t>> compute_direct(
    ep::routing const& r,
    geo::latlng const& origin,
    std::span<geo::latlng const> dests,
    double const max_seconds,
    double const radius_m,
    double const max_matching_distance,
    osr_parameters const& params,
    std::vector<walk_length>& lengths,
    bool const with_approach) {
  lengths.clear();
  auto out = std::vector<std::pair<std::uint32_t, std::uint16_t>>{};
  auto cand = std::vector<std::uint32_t>{};
  auto many = std::vector<osr::location>{};
  for (auto j = 0U; j != dests.size(); ++j) {
    if (geo::distance(origin, dests[j]) <= radius_m) {
      cand.push_back(j);
      many.push_back(osr::location{dests[j], osr::kNoLevel});
    }
  }
  if (many.empty()) {
    return out;
  }
  // The limits motis::ep::one_to_many_direct enforces, with its exceptions.
  auto const max_many = r.config_.get_limits().onetomany_max_many_;
  auto const max_direct_time_limit =
      r.config_.get_limits().street_routing_max_direct_seconds_;
  utl::verify<net::too_many_exception>(
      many.size() <= max_many,
      "number of many locations too high ({} > {}). The server admin can "
      "change this limit in config.yml with 'onetomany_max_many'. "
      "See documentation for details.",
      many.size(), max_many);
  utl::verify<net::too_many_exception>(
      max_seconds <= max_direct_time_limit,
      "maximun travel time too high ({} > {}). The server admin can "
      "change this limit in config.yml with "
      "'street_routing_max_direct_seconds'. "
      "See documentation for details.",
      max_seconds, max_direct_time_limit);
  // The search of motis::ep::one_to_many_direct (WALK, FOOT, no elevation
  // costs, forward) with every found path reconstructed.
  auto const profile =
      to_profile(api::ModeEnum::WALK, api::PedestrianProfileEnum::FOOT,
                 api::ElevationCostsEnum::NONE);
  auto const paths = osr::route(
      to_profile_parameters(profile, params), *r.w_, *r.l_, profile,
      osr::location{origin, osr::kNoLevel}, many,
      std::chrono::seconds{
          static_cast<std::chrono::seconds::rep>(max_seconds)},
      osr::direction::kForward, max_matching_distance, nullptr, nullptr,
      r.elevations_, [](auto&&) { return true; });
  for (auto k = 0U; k != paths.size(); ++k) {
    if (paths[k].has_value()) {
      out.emplace_back(
          cand[k], static_cast<std::uint16_t>(std::ceil(
                       static_cast<double>(paths[k]->duration_.count()) /
                       60.0)));
      lengths.push_back(path_length(*paths[k], origin, dests[cand[k]],
                                    osr::direction::kForward, with_approach));
    }
  }
  return out;
}

}  // namespace motis::accessibility
