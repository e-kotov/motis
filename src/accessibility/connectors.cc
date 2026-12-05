#include "motis/accessibility/connectors.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <map>
#include <stdexcept>
#include <string>
#include <thread>
#include <tuple>
#include <type_traits>
#include <variant>

#include "fmt/core.h"

#include "geo/latlng.h"

#include "osr/location.h"
#include "osr/routing/route.h"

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

walk_length path_length(osr::path const& p,
                        geo::latlng const& a,
                        geo::latlng const& b) {
  auto out = walk_length{.network_m_ = p.dist_};
  // Test hook for the correctness check only: a plausible bug (summing the
  // street segments and forgetting the partial end segments) that the check
  // against the router's own path lengths must reject.
  static auto const fault =
      std::getenv("MOTIS_ACC_WALK_METRES_FAULT") != nullptr;
  if (fault) {
    out.network_m_ = 0.0;
    for (auto const& s : p.segments_) {
      if (s.way_ != osr::way_idx_t::invalid()) {
        out.network_m_ += s.dist_;
      }
    }
  }
  if (p.segments_.empty() || p.segments_.front().polyline_.empty() ||
      p.segments_.back().polyline_.empty()) {
    return out;
  }
  // Both end segments start or end at the projection of the query position
  // onto its matched way (osr::lookup::get_node_candidate_path, the same-way
  // stretch and the short direct path alike). Which end belongs to which query
  // position depends on the search direction, so take the cheaper pairing.
  auto const& f = p.segments_.front().polyline_.front();
  auto const& l = p.segments_.back().polyline_.back();
  out.approach_m_ = std::min(geo::distance(a, f) + geo::distance(b, l),
                             geo::distance(a, l) + geo::distance(b, f));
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
    std::vector<std::vector<walk_length>>* const lengths) {
  auto results = std::vector<std::vector<n::routing::offset>>(points.size());
  auto raw_lengths = std::vector<std::vector<walk_length>>(
      lengths != nullptr ? points.size() : 0U);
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
      auto& li = raw_lengths[i];
      li.reserve(results[i].size());
      for (auto const& o : results[i]) {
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
          li.push_back(path_length(*p, point_pos,
                                   r.tt_->locations_.coordinates_[target]));
          found = true;
          break;
        }
        if (!found) {
          // Zero-cost offsets without a walk (equivalent / meta stops of a
          // tt_location start).
          if (o.duration().count() != 0) {
            throw std::runtime_error(fmt::format(
                "point {}: walking offset to location {} without a search", i,
                to_idx(target)));
          }
          li.push_back(walk_length{});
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
    // offset's walk length along. std::sort is not stable, so equal (target,
    // duration) keys are ordered by their original position; any of them is
    // the kept one in the stock order too, and they share target and minutes.
    auto idx = std::vector<std::uint32_t>(sorted.size());
    for (auto k = 0U; k != idx.size(); ++k) {
      idx[k] = k;
    }
    std::sort(begin(idx), end(idx), [&](auto const x, auto const y) {
      return std::tuple{to_idx(sorted[x].target()), sorted[x].duration(), x} <
             std::tuple{to_idx(sorted[y].target()), sorted[y].duration(), y};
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
    std::vector<walk_length>& lengths) {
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
      lengths.push_back(path_length(*paths[k], origin, dests[cand[k]]));
    }
  }
  return out;
}

}  // namespace motis::accessibility
