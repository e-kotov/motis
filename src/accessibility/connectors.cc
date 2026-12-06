#include "motis/accessibility/connectors.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <limits>
#include <map>
#include <stdexcept>
#include <string>
#include <thread>

#include "fmt/core.h"

#include "geo/latlng.h"

#include "osr/location.h"
#include "osr/routing/cost_search_limit.h"
#include "osr/routing/profiles/foot.h"
#include "osr/routing/route.h"

#include "motis-api/motis-api.h"
#include "motis/config.h"
#include "motis/endpoints/one_to_many.h"
#include "motis/endpoints/routing.h"
#include "motis/gbfs/routing_data.h"
#include "motis/osr/mode_to_profile.h"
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

std::vector<std::vector<point_connector>> compute_connectors(
    ep::routing const& r,
    std::span<place_t const> points,
    osr::direction const dir,
    std::chrono::seconds const max,
    double const max_matching_distance,
    osr_parameters const& params,
    unsigned const n_threads,
    std::chrono::steady_clock::time_point const deadline) {
  auto results = std::vector<std::vector<n::routing::offset>>(points.size());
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
      results[i] = r.get_offsets(
          nullptr, points[i], dir, {api::ModeEnum::WALK}, rental_options{},
          params, api::PedestrianProfileEnum::FOOT,
          api::ElevationCostsEnum::NONE, max, max_matching_distance, gbfs_rd,
          stats);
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
  for (auto i = 0U; i != points.size(); ++i) {
    auto& sorted = results[i];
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
  // one_to_many_direct rejects more than onetomany_max_many targets per call,
  // so send the candidates in chunks of at most that size, in candidate
  // order. Each target's walk is the shortest path from the origin; only the
  // set of targets sharing one search changes, so the result is expected to
  // equal that of one call with all candidates.
  auto const chunk = std::max<std::size_t>(
      1U, r.config_.get_limits().onetomany_max_many_);
  auto part = std::vector<osr::location>{};
  for (auto b = std::size_t{0U}; b < many.size(); b += chunk) {
    auto const e = std::min(many.size(), b + chunk);
    part.assign(begin(many) + static_cast<std::ptrdiff_t>(b),
                begin(many) + static_cast<std::ptrdiff_t>(e));
    auto const res = ep::one_to_many_direct(
        r.config_, *r.w_, *r.l_, api::ModeEnum::WALK,
        osr::location{origin, osr::kNoLevel}, part, max_seconds,
        max_matching_distance, osr::direction::kForward, params,
        api::PedestrianProfileEnum::FOOT, api::ElevationCostsEnum::NONE,
        r.elevations_, false);
    for (auto k = std::size_t{0U}; k != res.size(); ++k) {
      if (res[k].duration_.has_value()) {
        out.emplace_back(cand[b + k],
                         static_cast<std::uint16_t>(
                             std::ceil(*res[k].duration_ / 60.0)));
      }
    }
  }
  return out;
}

namespace {

osr::search_profile walk_profile() {
  return to_profile(api::ModeEnum::WALK, api::PedestrianProfileEnum::FOOT,
                    api::ElevationCostsEnum::NONE);
}

}  // namespace

walk_targets match_walk_targets(
    ep::routing const& r,
    std::span<geo::latlng const> dests,
    double const max_matching_distance,
    osr_parameters const& params,
    std::chrono::steady_clock::time_point const deadline) {
  auto const profile = walk_profile();
  auto const pp = to_profile_parameters(profile, params);
  auto t = walk_targets{};
  t.to_.reserve(dests.size());
  for (auto j = std::size_t{0U}; j != dests.size(); ++j) {
    if ((j % 1024U) == 0U && std::chrono::steady_clock::now() >= deadline) {
      throw deadline_exceeded{j, dests.size()};
    }
    t.to_.push_back(osr::location{dests[j], osr::kNoLevel});
    r.l_->match(pp, t.to_.back(), true, osr::direction::kForward,
                max_matching_distance, nullptr, profile, {}, t.match_);
  }
  return t;
}

std::chrono::seconds walk_search_budget(osr_parameters const& params,
                                        std::chrono::seconds const limit) {
  using foot = osr::foot<false>;
  // Way cost of the foot profile (osr foot.h way_cost): distance divided by
  // (speed - 0.2 on big streets, + 0.1 without motor vehicles), times the
  // fallback or trunk factor and the separate-sidewalk factor; the duration
  // is distance / speed. Below 0.3 m/s the big-street term is not a usable
  // bound (OSR's cost is not defined at or below 0.2 m/s); the ratio is then
  // taken at 0.3 m/s.
  constexpr auto kBigStreetSlowdown = 0.2;
  auto const s = std::max(static_cast<double>(params.pedestrian_speed_), 0.3);
  auto const ratio =
      std::max(foot::kFallbackCostFactor, foot::kTrunkCostFactor) *
      foot::kSidewalkSeparateCostFactor * s / (s - kBigStreetSlowdown);
  auto const needed =
      std::ceil(static_cast<double>(limit.count()) * ratio * 1.1) + 300.0;
  auto const pp = to_profile_parameters(walk_profile(), params);
  auto const covers = [&](std::uint32_t const b) {
    return static_cast<double>(osr::cost_search_limit(
               pp, osr::duration_t{static_cast<osr::duration_t::rep>(b)})) >=
           needed;
  };
  auto lo = static_cast<std::uint32_t>(limit.count());
  auto hi = static_cast<std::uint32_t>(osr::kMaxDuration.count()) - 1U;
  if (lo > hi || !covers(hi)) {
    return std::chrono::seconds{0};
  }
  while (lo < hi) {
    auto const mid = lo + (hi - lo) / 2U;
    if (covers(mid)) {
      hi = mid;
    } else {
      lo = mid + 1U;
    }
  }
  return std::chrono::seconds{lo};
}

std::vector<std::pair<std::uint32_t, std::uint16_t>> compute_walks(
    ep::routing const& r,
    geo::latlng const& origin,
    walk_targets const& t,
    std::chrono::seconds const limit,
    std::chrono::seconds const budget,
    double const max_matching_distance,
    osr_parameters const& params) {
  auto out = std::vector<std::pair<std::uint32_t, std::uint16_t>>{};
  if (t.to_.empty()) {
    return out;
  }
  auto const profile = walk_profile();
  auto const pp = to_profile_parameters(profile, params);
  auto const from = osr::location{origin, osr::kNoLevel};
  auto from_m = osr::match_result{};
  r.l_->match(pp, from, false, osr::direction::kForward, max_matching_distance,
              nullptr, profile, {}, from_m);
  auto const state = osr::route_one_to_many(
      pp, *r.w_, *r.l_, profile, from, t.to_, from_m[osr::match_idx_t{0U}],
      t.match_, budget, osr::direction::kForward, nullptr, nullptr,
      r.elevations_, [](osr::path const&) { return false; });
  auto const& res = state->results();
  for (auto k = std::size_t{0U}; k != res.size(); ++k) {
    auto const& p = res[k];
    if (p.has_value() && p->duration_.count() <= limit.count()) {
      out.emplace_back(static_cast<std::uint32_t>(k),
                       static_cast<std::uint16_t>(std::ceil(
                           static_cast<double>(p->duration_.count()) / 60.0)));
    }
  }
  return out;
}

}  // namespace motis::accessibility
